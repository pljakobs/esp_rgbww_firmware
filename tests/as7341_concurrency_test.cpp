// Regression test for exclusive sensor ownership between the periodic spectral
// measurement and the FD flicker capture (Sming Host, fake I2C sensor).
//
// Scenario reproduced from the bench: an external poller starts a spectral
// measurement every 40 ms (like the webapp/HA polling with interval_ms=1000);
// a flicker capture is requested while a measurement is in flight. The capture
// must be accepted, deferred until the measurement finishes, run without any
// interleaved SMUX operations, and the periodic measurements must resume
// afterwards.
#include <SmingCore.h>
#include "as7341_extension.h"
#include <cstdlib>
#include <cstring>

static void require(bool ok, const char* message)
{
	if(!ok) {
		Serial << "FAIL: " << message << endl;
		std::exit(1);
	}
}

// Emulates the AS7341 register file with instant SMUX execution, always-ready
// spectral data and a streaming FD FIFO, while recording SMUX ownership.
class FakeAs7341 : public As7341Extension
{
public:
	uint8_t registers[256]{};
	unsigned spectralSmuxWrites = 0;
	unsigned fdSmuxWrites = 0;
	unsigned interleaveViolations = 0;

	FakeAs7341()
	{
		registers[0x92] = 0x24; // chip ID
	}

private:
	bool read(uint8_t reg, uint8_t* data, size_t length) override
	{
		if(reg == 0xa3) { // STATUS2: spectral data always ready
			data[0] = 0x40;
			return true;
		}
		if(reg == 0xfd) { // FIFO_LVL: FD engine streams while FDEN is set
			data[0] = (registers[0x80] & 0x40) ? 32 : 0;
			return true;
		}
		if(reg == 0xfe) { // FDATA pops steady samples (supports bulk reads)
			for(size_t i = 0; i + 1 < length; i += 2) {
				data[i] = uint8_t(1000 & 0xff);
				data[i + 1] = uint8_t(1000 >> 8);
			}
			return true;
		}
		memcpy(data, registers + reg, length);
		return true;
	}

	bool write(uint8_t reg, const uint8_t* data, size_t length) override
	{
		if(reg == 0 && length == 20) { // SMUX RAM write: who owns the sensor?
			const bool fdMapping = data[19] == 0x60;
			if(fdMapping) {
				fdSmuxWrites++;
				if(busy()) interleaveViolations++; // FD SMUX during a measurement
			} else {
				spectralSmuxWrites++;
				// A spectral SMUX write is only legal while the FD state machine
				// is not touching the sensor; the deferred window (capture
				// pending, in-flight measurement finishing) is allowed.
				const auto state = flickerResult().state;
				if(state == As7341FdCapture::State::configuring ||
				   state == As7341FdCapture::State::capturing) {
					interleaveViolations++;
				}
			}
			return true;
		}
		memcpy(registers + reg, data, length);
		if(reg == 0x80 && (registers[0x80] & 0x10)) {
			registers[0x80] &= ~0x10; // SMUX commands complete instantly
		}
		return true;
	}
};

namespace
{
FakeAs7341* sensor;
Timer periodicTimer;
Timer kickoffTimer;
Timer verifyTimer;
Timer watchdogTimer;
unsigned measurementsCompleted = 0;
unsigned measurementsRefused = 0;
unsigned measurementsCompletedBeforeCapture = 0;
unsigned measurementsCompletedAtCaptureEnd = 0;
bool captureCompleted = false;

void finish()
{
	require(measurementsCompleted > measurementsCompletedAtCaptureEnd,
			"periodic measurements resume after the capture");
	require(sensor->interleaveViolations == 0, "no interleaved SMUX operations");
	Serial << "PASS: FD capture owns the sensor exclusively" << endl;
	std::exit(0);
}

void onCaptureComplete()
{
	captureCompleted = true;
	const auto& result = sensor->flickerResult();
	require(result.state == As7341FdCapture::State::complete, "capture completes");
	require(result.sampleCount == 200, "capture collected all samples");
	require(result.stats.flashCount == 0, "steady fake light has no flashes");
	require(measurementsCompleted >= 1, "the in-flight measurement finished first");
	require(sensor->fdSmuxWrites == 1, "capture configured the FD SMUX exactly once");
	require(sensor->interleaveViolations == 0, "no interleaved SMUX operations during capture");
	measurementsCompletedAtCaptureEnd = measurementsCompleted;
	verifyTimer.initializeMs(400, finish).startOnce();
}

void startCapture()
{
	require(sensor->busy(), "a periodic measurement is in flight when the capture is requested");
	measurementsCompletedBeforeCapture = measurementsCompleted;
	const char* errorMsg = "";
	require(sensor->startFlickerCapture({179, 6, 100, 5, 64}, onCaptureComplete, &errorMsg),
			"capture accepted while a measurement is running");
	require(sensor->flickerBusy(), "capture holds the sensor immediately");
	require(sensor->busy(), "the in-flight measurement keeps running");
	require(!sensor->start([]() {}), "new measurements are refused while the capture holds the sensor");
}

void periodicMeasurement()
{
	if(sensor->start([]() { measurementsCompleted++; })) {
		return;
	}
	measurementsRefused++;
}

void watchdogExpired()
{
	Serial << "FAIL: watchdog timeout; captureCompleted=" << captureCompleted
		   << " measurements=" << measurementsCompleted << " refused=" << measurementsRefused
		   << " flickerState=" << int(sensor->flickerResult().state) << endl;
	std::exit(1);
}
} // namespace

void init()
{
	Serial.begin(115200);
	fileSetFileSystem(&IFS::Host::getFileSystem());
	sensor = new FakeAs7341();
	sensor->configureBus(true);
	require(sensor->available(), "fake sensor detected");
	periodicTimer.initializeMs(40, periodicMeasurement).start();
	kickoffTimer.initializeMs(60, startCapture).startOnce();
	watchdogTimer.initializeMs(10000, watchdogExpired).startOnce();
}
