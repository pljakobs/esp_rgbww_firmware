#include "fd_capture.h"

#include <cmath>
#include <new>

namespace
{
constexpr uint8_t ENABLE = 0x80;
constexpr uint8_t CONFIG = 0x70; // INT_MODE bits 1:0; reachable only with REG_BANK set
constexpr uint8_t CFG0 = 0xa9;	 // REG_BANK bit 4
constexpr uint8_t CFG6 = 0xaf;
constexpr uint8_t CFG8 = 0xb1;	 // FD_AGC bit 3, SP_AGC bit 2
constexpr uint8_t FD_CFG0 = 0xd7; // FIFO_CFG0: bit7 FIFO_WRITE_FD
constexpr uint8_t FD_TIME1 = 0xd8;
constexpr uint8_t FD_TIME2 = 0xda;
constexpr uint8_t FD_STATUS = 0xdb;
constexpr uint8_t CONTROL = 0xfa;
constexpr uint8_t FIFO_MAP = 0xfc;
constexpr uint8_t FIFO_LVL = 0xfd;
constexpr uint8_t FDATA_L = 0xfe;

constexpr uint8_t ENABLE_PON = 0x01;
constexpr uint8_t ENABLE_SP_EN = 0x02;
constexpr uint8_t ENABLE_SMUXEN = 0x10;
constexpr uint8_t ENABLE_FDEN = 0x40;
constexpr uint8_t CFG8_AGC_MASK = 0x0c; // FD_AGC | SP_AGC
constexpr uint8_t FD_STATUS_SATURATION = 0x10;
constexpr uint8_t FD_STATUS_CLEAR_ALL = 0x3f;
constexpr uint8_t CONTROL_FIFO_CLR = 0x02;

constexpr uint32_t SMUX_TIMEOUT_MS = 1000;
constexpr uint32_t FIFO_STALL_TIMEOUT_MS = 1000;
constexpr uint8_t FIFO_CAPACITY = 128;

// SMUX configuration for flicker detection: all photodiodes disconnected
// except the flicker channel on ADC5 (Adafruit FDConfig, register 0x13 = 0x60).
constexpr uint8_t fdMapping[20] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60,
};
}

bool As7341FdCapture::writeByte(uint8_t reg, uint8_t value)
{
	return bus.write(reg, &value, 1);
}

bool As7341FdCapture::updateBits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t old;
	return bus.read(reg, &old, 1) && writeByte(reg, (old & ~mask) | (value & mask));
}

bool As7341FdCapture::readFifo(uint16_t* samples, uint32_t count)
{
	// Read FIFO entries in chunks to stay within the I2C buffer limit (32 B
	// on ESP32) and keep a single FIFO sample read (2 B) as the fallback.
	uint8_t bytes[64];
	while(count > 0) {
		uint32_t chunk = count;
		if(chunk > (sizeof(bytes) / 2)) {
			chunk = sizeof(bytes) / 2;
		}
		const size_t length = size_t(chunk) * 2;
		if(!bus.read(FDATA_L, bytes, length)) {
			if(chunk == 1 || !bus.read(FDATA_L, bytes, 2)) {
				return false;
			}
			chunk = 1;
		}
		for(uint32_t i = 0; i < chunk; ++i) {
			samples[i] = uint16_t(bytes[i * 2]) | (uint16_t(bytes[i * 2 + 1]) << 8);
		}
		samples += chunk;
		count -= chunk;
	}
	return true;
}

void As7341FdCapture::fail(const char* message)
{
	// A failed streaming capture has no complete data set; drop the partial
	// staging chunk so the host does not mistake it for the tail.
	sinkCount = 0;
	// Snapshot the key registers before cleanup so the error report can show
	// what the sensor looked like when the failure happened.
	current.debug.valid = bus.read(ENABLE, &current.debug.enable, 1) &&
						  bus.read(FD_STATUS, &current.debug.fdStatus, 1) &&
						  bus.read(FIFO_LVL, &current.debug.fifoLevel, 1);
	// Leave the sensor fully scrubbed (engines stopped, FIFO writes off, FIFO
	// flushed, status latches cleared): a failed capture must not poison the
	// next one — the sensor is never power-cycled between runs.
	const bool stopped = scrubEngines();
	current.state = State::error;
	current.error = stopped ? message : "FD capture and cleanup failed";
}

// Force a clean engine state regardless of what a previous run (or a crashed
// capture) left behind. A wedged FD/SMUX engine is not cleared by a plain
// PON-only write (bench: ENABLE stayed 0x51), so power the analog block down
// and back up: PON 0 -> 1 performs a power-on reset that clears every engine
// and restores register defaults. The caller reprograms everything afterwards.
bool As7341FdCapture::scrubEngines()
{
	return writeByte(ENABLE, 0) && writeByte(ENABLE, ENABLE_PON) && updateBits(FD_CFG0, 0x80, 0) &&
		   writeByte(CONTROL, CONTROL_FIFO_CLR) && writeByte(FD_STATUS, FD_STATUS_CLEAR_ALL);
}

void As7341FdCapture::reset()
{
	current = {};
	buffer.reset();
	sampleSink = nullptr;
	sinkCount = 0;
	targetSamples = 0;
}

void As7341FdCapture::abort()
{
	if(active()) {
		scrubEngines(); // best effort: the bus may already be gone
	}
	reset();
}

bool As7341FdCapture::start(const Settings& settings, uint32_t now)
{
	if(active() || !validate(settings)) {
		return false;
	}
	current = {};
	current.state = State::configuring;
	current.settings = settings;
	current.samplePeriodUs = samplePeriodUs(settings.fdTime);
	targetSamples = plannedSamples(settings);
	sum = 0;
	sumSquares = 0;
	emaMean16 = 0;
	emaDev16 = 0;
	inFlash = false;
	sinkCount = 0;
	// Streaming captures deliver samples through the sink as they are drained
	// and therefore need no retention buffer at all. Retained captures keep the
	// full 16 KB (worst case) until the host fetches the samples.
	buffer.reset();
	if(!streaming()) {
		buffer.reset(new(std::nothrow) uint16_t[targetSamples]);
		if(!buffer) {
			current.state = State::error;
			current.error = "insufficient memory for the capture buffer";
			return true;
		}
	}
	// The sensor is never power-cycled between runs: treat it as dirty from an
	// unknown previous state. Stop all engines (a free-running FD engine blocks
	// SMUX execution), stop FD-to-FIFO writes, flush the FIFO and clear stale
	// FD_STATUS latches — then VERIFY the engines actually stopped.
	if(!scrubEngines()) {
		fail("I2C engine scrub failed (bring-up phase)");
		return true;
	}
	uint8_t enable = 0;
	if(!bus.read(ENABLE, &enable, 1)) {
		fail("I2C ENABLE read-back failed (bring-up phase)");
		return true;
	}
	if((enable & (ENABLE_FDEN | ENABLE_SP_EN | ENABLE_SMUXEN)) != 0) {
		fail("FD/spectral engine did not stop (bring-up phase)");
		return true;
	}
	// Match the proven spectral path: select SPM mode in CONFIG (INT_MODE = 0;
	// the register sits in the 0x60-0x74 bank, so toggle REG_BANK around it).
	const bool modeConfigured = updateBits(CFG0, 0x10, 0x10) && updateBits(CONFIG, 0x03, 0);
	const bool bankRestored = updateBits(CFG0, 0x10, 0);
	// FD_AGC is enabled at power-on and overrides the explicit FD_GAIN, which
	// makes the flicker channel gain-insensitive (it regulates the output and
	// can clamp or zero out bright scenes). Force manual gain for both the
	// flicker and spectral engines so the raw FIFO data is linear in light.
	const bool gainConfigured = updateBits(CFG8, CFG8_AGC_MASK, 0);
	if(!modeConfigured || !bankRestored || !gainConfigured) {
		fail("I2C FD setup failed (FD configure phase)");
		return true;
	}
	// Route the flicker photodiode to ADC5 via a SMUX RAM write: SP_EN must be
	// off (verified above), set the SMUX write command, write the map, execute.
	if(!updateBits(CFG6, 0x18, 0x10) || !bus.write(0, fdMapping, sizeof(fdMapping)) ||
	   !updateBits(ENABLE, ENABLE_SMUXEN, ENABLE_SMUXEN)) {
		fail("I2C SMUX setup failed (FD configure phase)");
		return true;
	}
	phaseStarted = now;
	return true;
}

bool As7341FdCapture::beginCapture(uint32_t now)
{
	// SMUX done: program the FD timing and gain (AMS reference flow configures
	// them after the SMUX operation), enable FD-to-FIFO writes, flush stale
	// FIFO contents and status flags, then start the FD engine.
	const uint8_t fdTime2 = uint8_t((current.settings.gain << 3) | (current.settings.fdTime >> 8));
	if(!writeByte(FD_TIME1, uint8_t(current.settings.fdTime)) || !writeByte(FD_TIME2, fdTime2)) {
		return false;
	}
	if(!updateBits(FD_CFG0, 0x80, 0x80) || !writeByte(FIFO_MAP, 0) || !writeByte(CONTROL, CONTROL_FIFO_CLR) ||
	   !writeByte(FD_STATUS, FD_STATUS_CLEAR_ALL) || !updateBits(ENABLE, ENABLE_FDEN | ENABLE_SP_EN, ENABLE_FDEN)) {
		return false;
	}
	current.state = State::capturing;
	captureStarted = now;
	lastSampleAt = now;
	phaseStarted = now;
	return true;
}

void As7341FdCapture::flushSink()
{
	if(sinkCount == 0) {
		return;
	}
	if(sampleSink) {
		sampleSink(sinkChunk, sinkCount);
	}
	sinkCount = 0;
}

void As7341FdCapture::accept(uint16_t sample)
{
	if(streaming()) {
		sinkChunk[sinkCount++] = sample;
		if(sinkCount == sinkChunkSamples) {
			flushSink();
		}
	} else {
		buffer[current.sampleCount] = sample;
	}
	if(current.sampleCount == 0) {
		current.stats.minValue = sample;
		current.stats.maxValue = sample;
		emaMean16 = uint32_t(sample) << 4;
	} else {
		if(sample < current.stats.minValue) {
			current.stats.minValue = sample;
		}
		if(sample > current.stats.maxValue) {
			current.stats.maxValue = sample;
		}
	}
	current.sampleCount++;
	sum += sample;
	sumSquares += uint64_t(sample) * sample;

	// Transient flash counter against a rolling mean (EMA, alpha = 1/16).
	const uint32_t mean = emaMean16 >> 4;
	const uint32_t deviation = sample > mean ? sample - mean : mean - sample;
	if(current.sampleCount > 16) {
		uint32_t threshold = uint32_t(current.settings.flashSigma) * (emaDev16 >> 4);
		if(threshold < current.settings.flashMinDelta) {
			threshold = current.settings.flashMinDelta;
		}
		if(deviation > threshold) {
			if(!inFlash) {
				current.stats.flashCount++;
				inFlash = true;
			}
		} else {
			inFlash = false;
		}
	}
	emaMean16 = emaMean16 - (emaMean16 >> 4) + sample;
	emaDev16 = emaDev16 - (emaDev16 >> 4) + deviation;
}

void As7341FdCapture::finish(uint32_t now)
{
	// Deliver the tail of a streaming capture before the result is published.
	flushSink();
	// Leave the sensor scrubbed (engines stopped, FIFO writes off, FIFO
	// flushed) so the next capture or measurement starts from a clean state.
	if(!scrubEngines()) {
		fail("I2C FD stop failed (finish phase)");
		return;
	}
	const uint32_t n = current.sampleCount;
	if(n > 0) {
		const double mean = double(sum) / n;
		double variance = double(sumSquares) / n - mean * mean;
		if(variance < 0) {
			variance = 0;
		}
		current.stats.mean = float(mean);
		current.stats.stddev = float(std::sqrt(variance));
	}
	current.completedAt = now;
	current.state = State::complete;
}

void As7341FdCapture::poll(uint32_t now)
{
	if(current.state == State::configuring) {
		if(uint32_t(now - phaseStarted) > SMUX_TIMEOUT_MS) {
			fail("SMUX timeout (FD SMUX command did not complete)");
			return;
		}
		uint8_t enable;
		if(!bus.read(ENABLE, &enable, 1)) {
			fail("I2C ENABLE read failed (SMUX wait phase)");
			return;
		}
		if(enable & ENABLE_SMUXEN) {
			return;
		}
		if(!beginCapture(now)) {
			fail("I2C FD start failed (capture begin phase)");
		}
		return;
	}
	if(current.state != State::capturing) {
		return;
	}
	const uint32_t expectedMs = (targetSamples * current.samplePeriodUs) / 1000;
	if(uint32_t(now - captureStarted) > expectedMs * 2 + 2000) {
		fail("FD capture timeout (capture phase)");
		return;
	}
	uint8_t status;
	if(!bus.read(FD_STATUS, &status, 1)) {
		fail("I2C FD_STATUS read failed (capture phase)");
		return;
	}
	if(status & FD_STATUS_SATURATION) {
		current.stats.saturated = true;
		if(!writeByte(FD_STATUS, FD_STATUS_CLEAR_ALL)) {
			fail("I2C FD_STATUS clear failed (capture phase)");
			return;
		}
	}
	uint8_t level;
	if(!bus.read(FIFO_LVL, &level, 1)) {
		fail("I2C FIFO level read failed (capture phase)");
		return;
	}
	if(level >= FIFO_CAPACITY) {
		current.stats.fifoOverflow = true;
	}
	if(level == 0) {
		if(uint32_t(now - lastSampleAt) > FIFO_STALL_TIMEOUT_MS) {
			fail("FD FIFO stall (no samples arriving in capture phase)");
		}
		return;
	}
	uint32_t drain = level;
	const uint32_t remaining = targetSamples - current.sampleCount;
	if(drain > remaining) {
		drain = remaining;
	}
	if(drain == 0) {
		return;
	}
	uint16_t chunk[32];
	uint32_t remainingDrain = drain;
	while(remainingDrain > 0) {
		uint32_t readCount = remainingDrain;
		const uint32_t maxChunk = uint32_t(sizeof(chunk) / sizeof(chunk[0]));
		uint32_t maxPerRead = streaming() ? (sinkChunkSamples - sinkCount) : maxChunk;
		if(maxPerRead > maxChunk) {
			maxPerRead = maxChunk;
		}
		if(maxPerRead == 0) {
			flushSink();
			maxPerRead = maxChunk;
		}
		if(readCount > maxPerRead) {
			readCount = maxPerRead;
		}
		if(!readFifo(chunk, readCount)) {
			fail("I2C FIFO data read failed (capture phase)");
			return;
		}
		for(uint32_t i = 0; i < readCount; ++i) {
			accept(chunk[i]);
		}
		remainingDrain -= readCount;
	}
	lastSampleAt = now;
	if(current.sampleCount >= targetSamples) {
		finish(now);
	}
}
