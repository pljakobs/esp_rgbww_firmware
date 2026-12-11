#include "../extensions/as7341/fd_capture.h"
#include <cassert>
#include <cmath>
#include <cstring>
#include <deque>
#include <vector>

// Emulates the AS7341 register file plus the FD FIFO semantics used by the
// capture state machine: FIFO_LVL (0xFD) reports queued 16-bit entries and a
// two-byte read at FDATA_L (0xFE) pops one entry.
class FakeFdBus : public As7341Bus
{
public:
	uint8_t registers[256]{};
	std::deque<uint16_t> fifo;
	bool failRead = false;
	bool failWrite = false;
	int failRegister = -1;
	// ENABLE bits that a normal write cannot clear (models a wedged FD/SMUX
	// engine). Released by a power-down (PON=0), like the real power-on reset.
	uint8_t stickyEnable = 0;
	// ENABLE bits that no write can clear: fault model for the "engine did not
	// stop" bring-up failure path.
	uint8_t wedgedEnable = 0;
	uint32_t powerDowns = 0;
	std::vector<uint8_t> smux;

	bool read(uint8_t reg, uint8_t* data, size_t length) override
	{
		if(failRead || reg == failRegister) return false;
		if(reg == 0xfd) {
			data[0] = uint8_t(fifo.size() > 255 ? 255 : fifo.size());
			return true;
		}
		if(reg == 0xfe) {
			assert(length % 2 == 0);
			if(fifo.size() < length / 2) return false;
			for(size_t i = 0; i < length / 2; ++i) {
				const uint16_t sample = fifo.front();
				fifo.pop_front();
				data[i * 2] = uint8_t(sample);
				data[i * 2 + 1] = uint8_t(sample >> 8);
			}
			return true;
		}
		std::memcpy(data, registers + reg, length);
		return true;
	}

	bool write(uint8_t reg, const uint8_t* data, size_t length) override
	{
		if(failWrite || reg == failRegister) return false;
		if(reg == 0 && length == 20) {
			smux.assign(data, data + length);
			return true;
		}
		if(reg == 0x80) {
			if((data[0] & 0x01) == 0) {
				// Power-down: the analog block resets, releasing stuck engines.
				++powerDowns;
				stickyEnable = 0;
				registers[0x80] = wedgedEnable;
			} else {
				registers[0x80] = uint8_t((data[0] & ~stickyEnable) | stickyEnable | wedgedEnable);
			}
			return true;
		}
		std::memcpy(registers + reg, data, length);
		if(reg == 0xfa && (data[0] & 0x02)) {
			fifo.clear(); // CONTROL FIFO_CLR flushes the FIFO
		}
		return true;
	}

	void finishSmux()
	{
		// Models the real silicon: a running FD engine blocks SMUX command
		// execution, so SMUXEN only clears while FDEN is off.
		if((registers[0x80] & 0x40) == 0) {
			registers[0x80] &= ~0x10;
		}
	}

	void push(uint16_t sample)
	{
		if(fifo.size() < 128) {
			fifo.push_back(sample);
		}
	}
};

static void drainAll(As7341FdCapture& capture, FakeFdBus& bus, uint32_t& now)
{
	while(capture.result().state == As7341FdCapture::State::capturing && !bus.fifo.empty()) {
		now += 10;
		capture.poll(now);
	}
}

// Feeds samples in bursts small enough not to overflow the emulated FIFO.
static void feed(As7341FdCapture& capture, FakeFdBus& bus, const std::vector<uint16_t>& values, uint32_t& now)
{
	size_t next = 0;
	while(next < values.size()) {
		for(size_t i = 0; i < 50 && next < values.size(); ++i) {
			bus.push(values[next++]);
		}
		drainAll(capture, bus, now);
	}
}

int main()
{
	// Planning helpers and validation bounds.
	assert(As7341FdCapture::samplePeriodUs(179) == 500);
	assert(As7341FdCapture::plannedSamples({179, 6, 1000, 5, 64}) == 2000);
	assert(As7341FdCapture::plannedSamples({179, 6, 4000, 5, 64}) == 8000);
	assert(As7341FdCapture::plannedSamples({2047, 6, 50, 5, 64}) == 16);
	assert(!As7341FdCapture::validate({179, 11, 1000, 5, 64}));   // gain too high
	assert(!As7341FdCapture::validate({88, 6, 1000, 5, 64}));	  // fd_time too fast
	assert(!As7341FdCapture::validate({2048, 6, 1000, 5, 64}));   // fd_time too long
	assert(!As7341FdCapture::validate({179, 6, 4001, 5, 64}));	  // duration too long
	assert(!As7341FdCapture::validate({179, 6, 49, 5, 64}));	  // duration too short
	assert(!As7341FdCapture::validate({179, 6, 1000, 0, 64}));	  // sigma out of range

	FakeFdBus bus;
	As7341FdCapture capture(bus);
	assert(capture.result().state == As7341FdCapture::State::idle);

	// Rejects invalid settings without entering the error state.
	assert(!capture.start({179, 11, 1000, 5, 64}, 0));
	assert(capture.result().state == As7341FdCapture::State::idle);

	// Configuration replicates the proven spectral bring-up: PON only, SPM mode
	// via the banked CONFIG register, stale FIFO writes stopped, FD SMUX map
	// loaded. FD timing is programmed after the SMUX completes.
	As7341FdCapture::Settings settings{179, 9, 100, 5, 64};
	uint32_t now = 100;
	bus.registers[0x70] = 3; // stale INT_MODE (e.g. SYND) must be reset to SPM
	bus.registers[0xb1] = 0x08; // stale FD_AGC (power-on default) must be cleared
	assert(capture.start(settings, now));
	assert(capture.result().state == As7341FdCapture::State::configuring);
	assert(capture.result().samplePeriodUs == 500);
	assert((bus.registers[0x70] & 3) == 0);		   // INT_MODE = SPM
	assert((bus.registers[0xa9] & 0x10) == 0);	   // REG_BANK restored
	assert((bus.registers[0xb1] & 0x0c) == 0);	   // FD_AGC/SP_AGC disabled for manual gain
	assert((bus.registers[0xd7] & 0x80) == 0);	   // stale FIFO_WRITE_FD cleared
	assert(bus.registers[0xd8] == 0);			   // FD timing not yet programmed
	assert((bus.registers[0xaf] & 0x18) == 0x10);  // SMUX write command
	assert(bus.smux.size() == 20 && bus.smux[19] == 0x60); // flicker diode on ADC5
	assert((bus.registers[0x80] & 0x10) == 0x10);  // SMUXEN set
	assert((bus.registers[0x80] & 0x01) == 0x01);  // PON set
	assert((bus.registers[0x80] & 0x02) == 0);	   // SP_EN off during SMUX write
	assert(!capture.start(settings, now));		   // busy

	// SMUX still running: stays in configuring.
	now += 10;
	capture.poll(now);
	assert(capture.result().state == As7341FdCapture::State::configuring);

	// SMUX done: FD timing programmed, FIFO writes enabled, FIFO cleared,
	// FD engine started.
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	assert(capture.result().state == As7341FdCapture::State::capturing);
	assert(bus.registers[0xd8] == 179);			  // FD_TIME low byte
	assert(bus.registers[0xda] == (9 << 3));	  // FD_GAIN in bits 7:3, FD_TIME[10:8] = 0
	assert((bus.registers[0xd7] & 0x80) == 0x80); // FIFO_WRITE_FD
	assert(bus.registers[0xfa] == 0x02);		  // FIFO_CLR issued
	assert((bus.registers[0x80] & 0x40) == 0x40); // FDEN set
	assert((bus.registers[0x80] & 0x02) == 0);	  // spectral engine stays off

	// 100 ms at 500 us per sample = 200 samples. Steady light at 1000 counts
	// with a single-sample flash and a dip; the flash counter must see exactly
	// the two transient events and the saturation flag must latch.
	const uint32_t target = As7341FdCapture::plannedSamples(settings);
	assert(target == 200);
	std::vector<uint16_t> wave(target, 1000);
	wave[60] = 3000; // bright flash, one sample long
	wave[120] = 200; // dark dip
	bus.registers[0xdb] = 0x10; // FD saturation observed once
	feed(capture, bus, wave, now);
	assert(capture.result().state == As7341FdCapture::State::complete);
	assert(bus.registers[0x80] == 0x01);			  // scrubbed: PON only, FDEN off
	assert((bus.registers[0xd7] & 0x80) == 0);	  // FIFO writes stopped
	assert(bus.registers[0xdb] == 0x3f);		  // status cleared after saturation
	const auto& result = capture.result();
	assert(result.sampleCount == 200);
	assert(result.stats.minValue == 200);
	assert(result.stats.maxValue == 3000);
	assert(result.stats.flashCount == 2);
	assert(result.stats.saturated);
	assert(!result.stats.fifoOverflow);
	const double expectedMean = (1000.0 * 198 + 3000 + 200) / 200;
	assert(std::fabs(result.stats.mean - expectedMean) < 0.01);
	double sumsq = 1000.0 * 1000 * 198 + 3000.0 * 3000 + 200.0 * 200;
	const double expectedDev = std::sqrt(sumsq / 200 - expectedMean * expectedMean);
	assert(std::fabs(result.stats.stddev - expectedDev) < 0.01);
	assert(capture.samples()[0] == 1000);
	assert(capture.samples()[60] == 3000);
	assert(capture.samples()[120] == 200);

	// A multi-sample outlier run counts as one flash event.
	capture.reset();
	assert(capture.result().state == As7341FdCapture::State::idle);
	assert(capture.start({179, 6, 100, 5, 64}, now));
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	bus.registers[0xdb] = 0;
	{
		std::vector<uint16_t> run;
		for(uint32_t i = 0; i < 200; ++i) {
			run.push_back((i >= 100 && i < 104) ? 5000 : 500);
		}
		feed(capture, bus, run, now);
	}
	assert(capture.result().state == As7341FdCapture::State::complete);
	assert(capture.result().stats.flashCount == 1);
	assert(!capture.result().stats.saturated);

	// A full FIFO sets the overflow flag but is drained completely in one
	// poll (in bounded bulk reads), so no valid samples are lost.
	assert(capture.start({179, 6, 100, 5, 64}, now));
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	for(uint32_t i = 0; i < 200; ++i) {
		bus.push(500);
	}
	assert(bus.fifo.size() == 128); // FIFO full; additional writes are lost
	now += 10;
	capture.poll(now);
	assert(capture.result().sampleCount == 128); // entire FIFO drained
	// Feed the remaining samples after the overflowed burst; capture should
	// still complete and keep the overflow flag.
	for(uint32_t i = 0; i < 72; ++i) {
		bus.push(500);
	}
	drainAll(capture, bus, now);
	assert(capture.result().state == As7341FdCapture::State::complete);
	assert(capture.result().sampleCount == 200);
	assert(capture.result().stats.fifoOverflow);

	// SMUX timeout fails the capture with phase info and a register snapshot.
	assert(capture.start({179, 6, 100, 5, 64}, now));
	capture.poll(now + 1001);
	assert(capture.result().state == As7341FdCapture::State::error);
	assert(std::strcmp(capture.result().error, "SMUX timeout (FD SMUX command did not complete)") == 0);
	assert(capture.result().debug.valid);
	assert((capture.result().debug.enable & 0x10) == 0x10); // SMUXEN still set at failure

	// FIFO stall: no samples arriving for over a second fails the capture.
	now += 2000;
	assert(capture.start({179, 6, 100, 5, 64}, now));
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	assert(capture.result().state == As7341FdCapture::State::capturing);
	capture.poll(now + 1500);
	assert(capture.result().state == As7341FdCapture::State::error);
	assert(std::strcmp(capture.result().error, "FD FIFO stall (no samples arriving in capture phase)") == 0);
	assert(capture.result().debug.valid);
	assert(capture.result().debug.fifoLevel == 0);

	// I2C failure during configuration surfaces as an error result.
	bus.failWrite = true;
	assert(capture.start({179, 6, 100, 5, 64}, now));
	assert(capture.result().state == As7341FdCapture::State::error);
	bus.failWrite = false;

	// I2C failure while draining keeps the already-captured prefix.
	now += 2000;
	assert(capture.start({179, 6, 100, 5, 64}, now));
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	for(uint32_t i = 0; i < 10; ++i) {
		bus.push(700);
	}
	now += 10;
	capture.poll(now);
	assert(capture.result().sampleCount == 10);
	bus.failRegister = 0xfd;
	capture.poll(now + 10);
	assert(capture.result().state == As7341FdCapture::State::error);
	assert(std::strcmp(capture.result().error, "I2C FIFO level read failed (capture phase)") == 0);
	assert(!capture.result().debug.valid); // snapshot also failed on 0xfd
	assert(capture.result().sampleCount == 10);
	bus.failRegister = -1;

	// Every failure path leaves the sensor scrubbed: engines stopped (PON
	// only), FIFO writes off, FIFO flushed — nothing to poison the next run.
	assert(bus.registers[0x80] == 0x01);
	assert((bus.registers[0xd7] & 0x80) == 0);
	assert(bus.fifo.empty());

	// Dirty-state recovery: the sensor is never power-cycled, so a capture must
	// succeed even when a previous run (or foreign code) left the FD engine
	// free-running with a full FIFO and a SMUX command stuck pending —
	// the exact state seen on the bench (ENABLE=0x51, FIFO_LVL=128).
	now += 2000;
	bus.registers[0x80] = 0x51; // PON | SMUXEN (stuck) | FDEN (free-running)
	bus.registers[0xd7] = 0x80; // FIFO_WRITE_FD still on
	bus.registers[0xdb] = 0x3f; // stale status latches
	for(uint32_t i = 0; i < 128; ++i) {
		bus.push(1234); // FIFO completely full
	}
	assert(capture.start({179, 6, 100, 5, 64}, now));
	assert(capture.result().state == As7341FdCapture::State::configuring);
	assert((bus.registers[0x80] & 0x40) == 0); // FDEN forced off before SMUX
	assert(bus.fifo.empty());				   // stale FIFO contents flushed
	bus.finishSmux(); // executes now: the FD engine no longer blocks the SMUX
	now += 10;
	capture.poll(now);
	assert(capture.result().state == As7341FdCapture::State::capturing);
	{
		std::vector<uint16_t> clean(200, 800);
		feed(capture, bus, clean, now);
	}
	assert(capture.result().state == As7341FdCapture::State::complete);
	assert(capture.result().sampleCount == 200);
	assert(capture.result().stats.flashCount == 0);
	assert(bus.registers[0x80] == 0x01);

	// The exact bench condition: FDEN is stuck and a plain PON-only write does
	// not clear it (after round-3 the read-back was still ENABLE=0x51). The
	// power-on reset (ENABLE 0 -> PON) must recover the sensor.
	now += 2000;
	bus.registers[0x80] = 0x51; // PON | SMUXEN | FDEN
	bus.stickyEnable = 0x40;	// FDEN refuses a normal write
	bus.registers[0xd7] = 0x80; // FIFO_WRITE_FD still on
	const uint32_t powerDownsBefore = bus.powerDowns;
	assert(capture.start({179, 6, 100, 5, 64}, now));
	assert(bus.powerDowns > powerDownsBefore);	  // power cycle performed
	assert((bus.registers[0x80] & 0x40) == 0);	  // ...which clears stuck FDEN
	assert((bus.registers[0x80] & 0x10) == 0x10); // fresh SMUX command pending
	assert(capture.result().state == As7341FdCapture::State::configuring);
	bus.finishSmux();
	now += 10;
	capture.poll(now);
	assert(capture.result().state == As7341FdCapture::State::capturing);
	{
		std::vector<uint16_t> clean(200, 900);
		feed(capture, bus, clean, now);
	}
	assert(capture.result().state == As7341FdCapture::State::complete);
	assert(capture.result().sampleCount == 200);
	assert(bus.registers[0x80] == 0x01);

	// If the engines cannot be stopped even by a power cycle, bring-up fails
	// with a clear phase instead of a misleading SMUX timeout.
	now += 2000;
	bus.wedgedEnable = 0x40;
	assert(capture.start({179, 6, 100, 5, 64}, now));
	assert(capture.result().state == As7341FdCapture::State::error);
	assert(std::strcmp(capture.result().error, "FD/spectral engine did not stop (bring-up phase)") == 0);
	assert(capture.result().debug.valid);
	assert((capture.result().debug.enable & 0x40) == 0x40);
	bus.wedgedEnable = 0;

	return 0;
}
