#include "as7341_extension.h"

namespace
{
constexpr uint8_t address = 0x39;
}

As7341Extension::As7341Extension() : config("extension-as7341"), measurement(*this)
{
}

bool As7341Extension::read(uint8_t reg, uint8_t* data, size_t length)
{
	if(length > TwoWire::BUFFER_LENGTH) return false;
	Wire.beginTransmission(address);
	if(Wire.write(reg) != 1 || Wire.endTransmission(false) != TwoWire::I2C_ERR_SUCCESS) return false;
	if(Wire.requestFrom(address, uint8_t(length)) != length) return false;
	for(size_t i = 0; i < length; ++i) {
		int value = Wire.read();
		if(value < 0) return false;
		data[i] = uint8_t(value);
	}
	return true;
}

bool As7341Extension::write(uint8_t reg, const uint8_t* data, size_t length)
{
	if(length + 1 > TwoWire::BUFFER_LENGTH) return false;
	Wire.beginTransmission(address);
	if(Wire.write(reg) != 1 || Wire.write(data, length) != length) return false;
	return Wire.endTransmission() == TwoWire::I2C_ERR_SUCCESS;
}

void As7341Extension::configureBus(bool enabled)
{
	busEnabled = enabled;
	measurement.reset();
	flickerTimer.stop();
	flickerPending = false;
	flickerDeferred = false;
	flickerCompletion = nullptr;
	// Best-effort hardware scrub if a capture was interrupted mid-flight.
	flicker.abort();
	ExtensionAs7341::Root settings(config);
	present = enabled && settings.getEnabled() && measurement.detect();
	if(enabled && settings.getEnabled()) {
		debug_i("AS7341: %s", present ? "detected at 0x39" : "not detected at 0x39");
	}
}

As7341Extension::Settings As7341Extension::settings()
{
	ExtensionAs7341::Root root(config);
	return {root.getEnabled(), root.getIntervalMs(), root.getAtime(), root.getAstep(), root.getGain()};
}

bool As7341Extension::setSettings(const Settings& next)
{
	if(busy() || flickerPending || next.intervalMs < 200 || next.intervalMs > 3600000 || next.gain > 10) return false;
	const auto previous = settings();
	{
		ExtensionAs7341::Root root(config);
		auto update = root.update();
		if(!update) return false;
		update.setEnabled(next.enabled);
		update.setIntervalMs(next.intervalMs);
		update.setAtime(next.atime);
		update.setAstep(next.astep);
		update.setGain(next.gain);
		if(!update.commit()) {
			update.setEnabled(previous.enabled);
			update.setIntervalMs(previous.intervalMs);
			update.setAtime(previous.atime);
			update.setAstep(previous.astep);
			update.setGain(previous.gain);
			update.clearDirty();
			return false;
		}
	}
	configureBus(busEnabled);
	return true;
}

bool As7341Extension::start(std::function<void()> onCompletion)
{
	if(!present || busy() || flickerPending) return false;
	ExtensionAs7341::Root settings(config);
	As7341Measurement::Settings requested{settings.getAtime(), settings.getAstep(), settings.getGain()};
	completion = std::move(onCompletion);
	if(!measurement.start(requested, millis())) {
		completion = nullptr;
		return false;
	}
	pending = true;
	timer.initializeMs(10, TimerDelegate(&As7341Extension::poll, this)).start();
	return true;
}

void As7341Extension::poll()
{
	measurement.poll(millis());
	if(measurement.result().state != As7341Measurement::State::measuring) {
		timer.stop();
		pending = false;
		auto callback = std::move(completion);
		completion = nullptr;
		if(callback) callback();
		// A capture waiting for exclusive sensor ownership starts now.
		if(flickerDeferred) launchFlicker();
	}
}

bool As7341Extension::startFlickerCapture(const As7341FdCapture::Settings& settings,
										  std::function<void()> onCompletion, const char** errorMsg,
										  As7341FdCapture::SampleSink sampleSink)
{
	auto describe = [&](const char* message) {
		if(errorMsg) *errorMsg = message;
		return false;
	};
	if(!present) return describe("extension unavailable");
	if(flickerPending) return describe("capture busy");
	if(!As7341FdCapture::validate(settings)) return describe("invalid capture settings");
	// A retained capture needs up to 16 KB for the sample buffer; refuse when
	// that would squeeze the heap below a safety floor. A streaming capture has
	// no retention buffer, so only the webserver headroom is required.
	const bool streaming = static_cast<bool>(sampleSink);
	const uint32_t bytes = streaming ? 0 : As7341FdCapture::plannedSamples(settings) * sizeof(uint16_t);
	if(system_get_free_heap_size() < bytes + 24576) return describe("insufficient free heap");
	flicker.reset(); // drop a previous result and any previous sink
	flickerSettings = settings;
	flicker.setSampleSink(std::move(sampleSink));
	flickerCompletion = std::move(onCompletion);
	flickerPending = true;
	if(busy()) {
		// Hold the sensor: let the in-flight spectral measurement finish, then
		// start the capture from poll(). flickerPending already blocks any new
		// spectral measurement until the capture completes.
		flickerDeferred = true;
		return true;
	}
	launchFlicker();
	return true;
}

void As7341Extension::launchFlicker()
{
	flickerDeferred = false;
	if(!flicker.start(flickerSettings, millis())) {
		// Cannot happen (settings validated, no capture active); fail closed.
		flickerPending = false;
		flicker.clearSampleSink();
		auto callback = std::move(flickerCompletion);
		flickerCompletion = nullptr;
		if(callback) callback();
		return;
	}
	// One-shot, self-rescheduling poll. A repeating timer posts a queue event on
	// every tick even while the previous I2C drain is still running, so a drain
	// that takes longer than the interval piles events into the shared Sming
	// queue (TCP/IP, LED dispatch, other timers) and eventually fills it. Using a
	// one-shot timer keeps at most one poll outstanding.
	flickerTimer.initializeMs(2, TimerDelegate(&As7341Extension::pollFlicker, this)).startOnce();
}

void As7341Extension::pollFlicker()
{
	const uint32_t before = flicker.result().sampleCount;
	flicker.poll(millis());
	if(flicker.active()) {
		// Re-arm only after this drain returned. Drain promptly while samples
		// are arriving; idle slowly (just watching SMUX/status) otherwise.
		const bool progress = flicker.result().sampleCount != before;
		flickerTimer.initializeMs(progress ? 2 : 10, TimerDelegate(&As7341Extension::pollFlicker, this)).startOnce();
		return;
	}
	flickerTimer.stop();
	flickerPending = false;
	// The sink is only used during the capture; release it (and the state
	// it captures) before handing control to the completion callback.
	flicker.clearSampleSink();
	auto callback = std::move(flickerCompletion);
	flickerCompletion = nullptr;
	if(callback) callback();
}
