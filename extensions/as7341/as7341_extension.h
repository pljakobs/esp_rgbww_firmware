#pragma once

#include "fd_capture.h"
#include "measurement.h"
#include <SmingCore.h>
#include <Wire.h>
#include <extension_as7341.h>
#include <functional>

class As7341Extension : private As7341Bus
{
public:
	struct Settings {
		bool enabled;
		uint32_t intervalMs;
		uint8_t atime;
		uint16_t astep;
		uint8_t gain;
	};
	As7341Extension();
	void configureBus(bool enabled);
	Settings settings();
	bool setSettings(const Settings& next);
	bool available() const { return present; }
	bool busy() const { return pending; }
	bool start(std::function<void()> completion);
	const As7341Measurement::Result& result() const { return measurement.result(); }
	// Flicker-detection raw FIFO capture; takes exclusive ownership of the
	// sensor: an in-flight spectral measurement finishes first (the capture is
	// deferred until it completes), and new spectral measurements are refused
	// until the capture ends. Pass a sampleSink to stream samples out while the
	// capture runs; no retention buffer is allocated in that case.
	bool startFlickerCapture(const As7341FdCapture::Settings& settings, std::function<void()> completion,
							 const char** errorMsg = nullptr,
							 As7341FdCapture::SampleSink sampleSink = nullptr);
	bool flickerBusy() const { return flickerPending; }
	const As7341FdCapture::Result& flickerResult() const { return flicker.result(); }
	const uint16_t* flickerSamples() const { return flicker.samples(); }
	static constexpr const char* id = "spectrum-1";

private:
	bool read(uint8_t reg, uint8_t* data, size_t length) override;
	bool write(uint8_t reg, const uint8_t* data, size_t length) override;
	void poll();
	void pollFlicker();
	void launchFlicker();
	ExtensionAs7341 config;
	As7341Measurement measurement;
	As7341FdCapture flicker{*this};
	As7341FdCapture::Settings flickerSettings{};
	Timer timer;
	Timer flickerTimer;
	std::function<void()> completion;
	std::function<void()> flickerCompletion;
	bool present = false;
	bool pending = false;
	bool flickerPending = false;
	bool flickerDeferred = false;
	bool busEnabled = false;
};
