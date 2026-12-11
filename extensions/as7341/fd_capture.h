#pragma once

#include "measurement.h"
#include <functional>
#include <memory>

/**
 * Flicker-detection raw capture for the AS7341.
 *
 * Uses the sensor's FD (flicker detection) engine with FIFO_WRITE_FD enabled so
 * every FD integration result (16 bit) lands in the 128-entry on-chip FIFO.
 * The state machine drains the FIFO over I2C into a RAM buffer and computes
 * cheap statistics on-device; raw samples stay available for host-side FFT.
 *
 * Register map (AS7341 datasheet AMS DS000504):
 *  - ENABLE   0x80: PON bit0, SP_EN bit1, SMUXEN bit4, FDEN bit6
 *  - CFG6     0xAF: SMUX_CMD bits 4:3 (0x10 = write SMUX config from RAM)
 *  - FD_CFG0  0xD7: FIFO_WRITE_FD bit7 (FD results are written to the FIFO)
 *  - FD_TIME1 0xD8: FD_TIME[7:0]
 *  - FD_TIME2 0xDA: FD_GAIN[4:0] bits 7:3, FD_TIME[10:8] bits 2:0
 *  - FD_STATUS 0xDB: FD_SATURATION_DETECTED bit4, FD_MEASUREMENT_VALID bit5
 *    (write 1 to clear)
 *  - CONTROL  0xFA: FIFO_CLR bit1
 *  - FIFO_MAP 0xFC: spectral-to-FIFO mapping (kept 0: FD data only)
 *  - FIFO_LVL 0xFD: number of 16-bit entries currently buffered
 *  - FDATA_L/H 0xFE/0xFF: reading pops one 16-bit FIFO entry
 *
 * One FD sample takes (FD_TIME + 1) * 2.78 us, so FD_TIME = 179 gives a
 * ~500 us period (~2 kS/s), the "natural" FD rate used for mains flicker.
 */
class As7341FdCapture
{
public:
	enum class State { idle, configuring, capturing, complete, error };

	struct Settings {
		uint16_t fdTime = 179;		 // FD integration steps; period = (fdTime+1)*2.78us
		uint8_t gain = 6;			 // FD_GAIN, same encoding as AGAIN: 0=0.5x .. 10=512x
		uint16_t durationMs = 1000;  // requested capture window
		uint8_t flashSigma = 5;		 // transient counter: deviation > sigma * rolling MAD
		uint16_t flashMinDelta = 64; // absolute floor (counts) for the transient threshold
	};

	struct Stats {
		uint16_t minValue = 0;
		uint16_t maxValue = 0;
		float mean = 0;
		float stddev = 0;
		uint32_t flashCount = 0; // runs of consecutive outlier samples count once
		bool saturated = false;  // FD_STATUS saturation seen during the capture
		bool fifoOverflow = false; // FIFO level hit capacity: samples were lost
	};

	// Register snapshot taken when a capture fails, for remote diagnosis.
	struct Debug {
		bool valid = false;
		uint8_t enable = 0;   // ENABLE (0x80) at the time of failure
		uint8_t fdStatus = 0; // FD_STATUS (0xDB)
		uint8_t fifoLevel = 0; // FIFO_LVL (0xFD)
	};

	struct Result {
		State state = State::idle;
		const char* error = "";
		Settings settings{};
		Stats stats{};
		Debug debug{};
		uint32_t sampleCount = 0;
		uint32_t samplePeriodUs = 0;
		uint32_t completedAt = 0;
	};

	// Receives drained FIFO samples in order while a streaming capture runs.
	// The pointer is only valid for the duration of the call.
	using SampleSink = std::function<void(const uint16_t* samples, uint32_t count)>;

	// 8000 samples * 2 bytes = 16 KB RAM for the retained (HTTP) capture buffer.
	// A capture started with a SampleSink streams samples out as they are
	// drained and does NOT allocate this buffer.
	static constexpr uint32_t maxSamples = 8000;
	static constexpr uint16_t minFdTime = 89;	// ~250us period (~4 kS/s): faster overruns the I2C drain
	static constexpr uint16_t maxFdTime = 2047; // FD_TIME is 11 bits
	static constexpr uint16_t minDurationMs = 50;
	static constexpr uint16_t maxDurationMs = 4000;

	explicit As7341FdCapture(As7341Bus& bus) : bus(bus)
	{
	}

	static uint32_t samplePeriodUs(uint16_t fdTime)
	{
		return (uint32_t(fdTime) + 1) * 278 / 100;
	}

	static uint32_t plannedSamples(const Settings& settings)
	{
		const uint32_t period = samplePeriodUs(settings.fdTime);
		uint32_t target = (uint32_t(settings.durationMs) * 1000) / period;
		if(target < 16) {
			target = 16;
		}
		return target > maxSamples ? maxSamples : target;
	}

	static bool validate(const Settings& settings)
	{
		return settings.gain <= 10 && settings.fdTime >= minFdTime && settings.fdTime <= maxFdTime &&
			   settings.durationMs >= minDurationMs && settings.durationMs <= maxDurationMs &&
			   settings.flashSigma >= 1 && settings.flashSigma <= 16;
	}

	// Returns false only when a capture is already running or settings are invalid;
	// allocation or I2C failures surface through result().state == State::error.
	bool start(const Settings& settings, uint32_t now);
	void poll(uint32_t now);
	void reset();
	// Best-effort hardware scrub + state reset for teardown paths (e.g. an I2C
	// bus reconfiguration) that may interrupt an active capture. Also drops any
	// installed sample sink.
	void abort();
	// Install (or replace) the streaming sink. A capture started afterwards
	// allocates no retention buffer; samples are delivered in capture order.
	// clearSampleSink() must be called after the capture to release the sink.
	void setSampleSink(SampleSink sink)
	{
		sampleSink = std::move(sink);
		sinkCount = 0;
	}
	void clearSampleSink()
	{
		sampleSink = nullptr;
		sinkCount = 0;
	}
	bool streaming() const
	{
		return static_cast<bool>(sampleSink);
	}
	bool active() const
	{
		return current.state == State::configuring || current.state == State::capturing;
	}
	const Result& result() const
	{
		return current;
	}
	// Raw sample buffer; nullptr when the capture was streamed (no retention).
	const uint16_t* samples() const
	{
		return buffer.get();
	}

private:
	bool writeByte(uint8_t reg, uint8_t value);
	bool updateBits(uint8_t reg, uint8_t mask, uint8_t value);
	bool readFifo(uint16_t* samples, uint32_t count);
	bool scrubEngines();
	bool beginCapture(uint32_t now);
	void finish(uint32_t now);
	void fail(const char* message);
	void accept(uint16_t sample);
	void flushSink();

	As7341Bus& bus;
	Result current{};
	std::unique_ptr<uint16_t[]> buffer;
	// Bounded staging buffer used only in streaming mode. 128 samples = 256 B
	// keeps the websocket frame count low without allocating on the heap.
	static constexpr uint32_t sinkChunkSamples = 128;
	SampleSink sampleSink;
	uint16_t sinkChunk[sinkChunkSamples]{};
	uint32_t sinkCount = 0;
	uint32_t targetSamples = 0;
	uint32_t phaseStarted = 0;
	uint32_t captureStarted = 0;
	uint32_t lastSampleAt = 0;
	// running statistics
	uint64_t sum = 0;
	uint64_t sumSquares = 0;
	// transient-flash detector: EMA of mean and of absolute deviation, Q4 fixed point
	uint32_t emaMean16 = 0;
	uint32_t emaDev16 = 0;
	bool inFlash = false;
};
