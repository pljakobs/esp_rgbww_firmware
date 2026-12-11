
/**
 * @file
 * @author  Patrick Jahns http://github.com/patrickjahns
 *          Peter Jakobs http://github.com/pljakobs
 *
 *
 * @section LICENSE
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details at
 * https://www.gnu.org/copyleft/gpl.html
 *
 * @section DESCRIPTION
 *
 *
 */

#include <RGBWWCtrl.h>
#include <pwmchannelplanner.h>
#include <CallbackTiming.h>
#include <FadeTiming.h>
#ifdef ARCH_ESP32
#include <Esp32PwmPlatform.h>
#include <pwmboardprofile.h>
#if FADE_TIMING_DIAGNOSTICS
#include <RGBWWLed/RGBWWLedService.h>
#endif
#endif

#include <Wiring/WVector.h>
#include <Wiring/SplitString.h>

#include <cstdlib>
#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#if FADE_TIMING_DIAGNOSTICS && defined(ARCH_ESP32)
void rgbwwLedTimingTrace(RGBWWServiceTrace event, const RGBWWLed* light, uint32_t value, uint32_t detail)
{
	if(!FadeTiming::serviceEnabled()) return;
	uint32_t index = UINT32_MAX;
	if(light != nullptr) {
		for(const auto& entry : app.lights) {
			if(entry.led.get() != light) continue;
			if(!FadeTiming::selected(entry.index)) return;
			index = entry.index;
			break;
		}
		if(index == UINT32_MAX) return;
	}
	FadeTiming::record(static_cast<FadeTiming::Event>(event), index, value, detail);
}
#endif

namespace
{
bool selectLightType(const String& type, unsigned pinCount, LightType& lightType)
{
	unsigned expectedPins = 0;
	if(type == F("RGBWWCW")) {
		lightType = LightType::RGBWWCW;
		expectedPins = 5;
	} else if(type == F("RGBWW")) {
		lightType = LightType::RGBWW;
		expectedPins = 4;
	} else if(type == F("RGBCW")) {
		lightType = LightType::RGBCW;
		expectedPins = 4;
	} else if(type == F("RGB")) {
		lightType = LightType::RGB;
		expectedPins = 3;
	} else if(type == F("WWCW")) {
		lightType = LightType::WWCW;
		expectedPins = 2;
	} else if(type == F("WW")) {
		lightType = LightType::WW;
		expectedPins = 1;
	} else if(type == F("CW")) {
		lightType = LightType::CW;
		expectedPins = 1;
	} else if(type == F("SINGLE")) {
		lightType = LightType::SINGLE;
		expectedPins = 1;
	} else {
		return false;
	}
	return pinCount == expectedPins;
}

struct ResolvedLight {
	String id;
	String name;
	uint16_t index = 0;
	bool isDefault = false;
	LightType type;
	std::array<int, 5> pins{{-1, -1, -1, -1, -1}};
#ifdef ARCH_ESP32
	PwmChannelPlanner::ChannelMap channels;
#endif
};
template <typename PinDatabase>
bool claimSocPin(const PinDatabase& pinDatabase, const String& soc, int gpio, const String& function,
				 std::array<bool, 256>& claimed)
{
	if(gpio < 0 || gpio >= int(claimed.size()) || claimed[gpio]) {
		return false;
	}
	for(auto available : pinDatabase.availablePins) {
		if(available.getSoc() != soc) {
			continue;
		}
		for(auto capability : available.pins) {
			if(capability.getGpio() != gpio) {
				continue;
			}
			const uint8_t capabilities = capability.getCapability();
			if(capabilities & CAPA_RESERVED) {
				return false;
			}
			if(function == F("light.pwm")) {
				if(!(capabilities & CAPA_OUTPUT) || !(capabilities & CAPA_PWM)) {
					return false;
				}
			} else if(!(capabilities & CAPA_INPUT) ||
				  ((function == F("i2c.sda") || function == F("i2c.scl")) && !(capabilities & CAPA_OUTPUT))) {
				return false;
			}
			claimed[gpio] = true;
			return true;
		}
	}
	return false;
}

template <typename Hardware, typename PinDatabase>
bool resolveConfiguredLights(const Hardware& hardware, const PinDatabase& pinDatabase, const String& runtimeSoc,
								 std::vector<ResolvedLight>& result, String& error)
{
	result.clear();
	const auto& configuration = hardware.configuration;
	if(configuration.lights.getItemCount() == 0 && configuration.buttons.getItemCount() == 0 &&
	   configuration.buses.getItemCount() == 0 && !configuration.system.getClearConfigEnabled()) {
		return true;
	}
	const String soc = configuration.getSoc();
	if(!soc.length() || (runtimeSoc != F("host") && soc != runtimeSoc)) {
		error = F("Configured SoC does not match this firmware");
		return false;
	}
	std::array<bool, 256> claimed{};
	if(configuration.system.getClearConfigEnabled() &&
	   !claimSocPin(pinDatabase, soc, configuration.system.getClearConfigPin(), F("system.clear_config"), claimed)) {
		error = F("Invalid or conflicting clear input");
		return false;
	}
	for(auto button : configuration.buttons) {
		if(!claimSocPin(pinDatabase, soc, button.getPin(), F("button.input"), claimed)) {
			error = F("Invalid or conflicting button input");
			return false;
		}
	}
#if STATUS_DISPLAY
	bool displayBusConfigured = false;
#endif
	for(auto bus : configuration.buses) {
#if STATUS_DISPLAY
		const bool usesDisplayBus = bus.getSda() == STATUS_DISPLAY_SDA && bus.getScl() == STATUS_DISPLAY_SCL;
		displayBusConfigured = displayBusConfigured || usesDisplayBus;
#endif
		if(!claimSocPin(pinDatabase, soc, bus.getSda(), F("i2c.sda"), claimed) ||
		   !claimSocPin(pinDatabase, soc, bus.getScl(), F("i2c.scl"), claimed)) {
			error = F("Invalid or conflicting I2C pins");
			return false;
		}
	}
#if STATUS_DISPLAY
	if(!displayBusConfigured) {
		if(!claimSocPin(pinDatabase, soc, STATUS_DISPLAY_SDA, F("i2c.sda"), claimed) ||
		   !claimSocPin(pinDatabase, soc, STATUS_DISPLAY_SCL, F("i2c.scl"), claimed)) {
			error = F("Compiled display I2C pins are unavailable or conflicting");
			return false;
		}
	}
#endif
	unsigned defaultCount = 0;
	for(auto configured : configuration.lights) {
		ResolvedLight resolved;
		resolved.id = configured.getId();
		resolved.name = configured.getName();
		resolved.index = configured.getIndex();
		resolved.isDefault = configured.getIsDefault();
		defaultCount += resolved.isDefault;
		if(!resolved.id.length() || std::any_of(result.begin(), result.end(), [&](const ResolvedLight& other) {
			   return other.id == resolved.id || other.index == resolved.index;
		   })) {
			error = F("Duplicate or empty virtual-light ID");
			return false;
		}
		const unsigned pinCount = configured.pins.getItemCount();
		if(pinCount > 5 || !selectLightType(configured.getType(), pinCount, resolved.type)) {
			error = F("Invalid light type or pin count");
			return false;
		}
		std::array<int, 5> channelPins{};
		channelPins.fill(-1);
		std::array<unsigned, 5> channelOrder{{0, 1, 2, 3, 4}};
		switch(resolved.type) {
		case LightType::RGB:
			break;
		case LightType::RGBWW:
			break;
		case LightType::RGBCW:
			channelOrder = {{0, 1, 2, 4, 0}};
			break;
		case LightType::RGBWWCW:
			break;
		case LightType::WWCW:
			channelOrder = {{3, 4, 0, 0, 0}};
			break;
		case LightType::WW:
		case LightType::SINGLE:
			channelOrder = {{3, 0, 0, 0, 0}};
			break;
		case LightType::CW:
			channelOrder = {{4, 0, 0, 0, 0}};
			break;
		}
		for(unsigned pinIndex = 0; pinIndex < pinCount; ++pinIndex) {
			if(!claimSocPin(pinDatabase, soc, configured.pins[pinIndex], F("light.pwm"), claimed)) {
				error = F("Unknown, unavailable or conflicting PWM output");
				return false;
			}
			const unsigned channel = channelOrder[pinIndex];
			if(channelPins[channel] >= 0) {
				error = F("Duplicate light channel assignment");
				return false;
			}
			channelPins[channel] = configured.pins[pinIndex];
		}
		resolved.pins = channelPins;
		result.push_back(std::move(resolved));
	}
	if(!result.empty() && defaultCount != 1) {
		error = F("Exactly one configured light must be the default");
		return false;
	}
	return true;
}

#ifdef ARCH_ESP32
template <typename PwmSettings>
bool makePwmBankConfigs(const PwmSettings& settings, std::array<Esp32HardwarePwm::Config, 2>& config, String& error)
{
	if(settings.timer.getFrequency() <= 0) {
		error = F("Invalid PWM frequency");
		return false;
	}
	const int timerNumber = settings.timer.getNumber();
	if(timerNumber < 0 || timerNumber >= ESP32_PWM_MAX_TIMERS) {
		error = F("Invalid PWM timer number");
		return false;
	}

	if(!ESP32_PWM_VALIDATE_RESOLUTION(settings.timer.getResolution())) {
		error = F("Unsupported PWM resolution");
		return false;
	}
	auto& primary = config[0];
	auto& secondary = config[1];
	primary.timer.frequency = settings.timer.getFrequency();
	primary.timer.resolution = static_cast<ledc_timer_bit_t>(settings.timer.getResolution());
	primary.timer.timer_num = static_cast<ledc_timer_t>(timerNumber);
	const auto speedMode = settings.timer.getSpeedMode();
#if ESP32_PWM_HAS_HIGH_SPEED_MODE
	if(speedMode == AppConfig::ContainedHardware::ContainedPwm::TimerSpeedMode::HIGHSPEED) {
		primary.timer.speed_mode = LEDC_HIGH_SPEED_MODE;
		secondary.timer.speed_mode = LEDC_LOW_SPEED_MODE;
	} else if(speedMode == AppConfig::ContainedHardware::ContainedPwm::TimerSpeedMode::LOWSPEED) {
		primary.timer.speed_mode = LEDC_LOW_SPEED_MODE;
		secondary.timer.speed_mode = LEDC_HIGH_SPEED_MODE;
	} else {
		error = F("Unsupported PWM speed mode");
		return false;
	}
#else
	if(speedMode != AppConfig::ContainedHardware::ContainedPwm::TimerSpeedMode::LOWSPEED) {
		error = F("Unsupported PWM speed mode");
		return false;
	}
	primary.timer.speed_mode = LEDC_LOW_SPEED_MODE;
#endif
	secondary.timer.frequency = primary.timer.frequency;
	secondary.timer.resolution = primary.timer.resolution;
	secondary.timer.timer_num = primary.timer.timer_num;
	secondary.timer.clk_cfg = primary.timer.clk_cfg;

	primary.spreadSpectrum.mode = settings.spreadSpectrum.getMode() ==
		AppConfig::ContainedHardware::ContainedPwm::SpreadSpectrumMode::ON
		? Esp32HardwarePwm::SpreadSpectrumMode::ON : Esp32HardwarePwm::SpreadSpectrumMode::OFF;
	const int64_t width = settings.spreadSpectrum.getWidth();
	const int64_t subsampling = settings.spreadSpectrum.getSubsampling();
	const int64_t gate = settings.spreadSpectrum.getGate();
	if(primary.spreadSpectrum.mode == Esp32HardwarePwm::SpreadSpectrumMode::ON &&
	   (width < 0 || width >= 100 || subsampling <= 0 || subsampling > UINT16_MAX || gate < 0 || gate > 100)) {
		error = F("Invalid PWM spread spectrum settings");
		return false;
	}
	primary.spreadSpectrum.WidthPercent = settings.spreadSpectrum.getWidth();
	primary.spreadSpectrum.Subsampling = settings.spreadSpectrum.getSubsampling();
	primary.spreadSpectrum.GateDutyPercent = settings.spreadSpectrum.getGate();
	secondary.spreadSpectrum = primary.spreadSpectrum;
	primary.phaseShift.mode = settings.phaseShift.getMode() ==
		AppConfig::ContainedHardware::ContainedPwm::PhaseShiftMode::ON
		? Esp32HardwarePwm::PhaseShiftMode::AUTO : Esp32HardwarePwm::PhaseShiftMode::OFF;
	secondary.phaseShift = primary.phaseShift;
	return true;
}

bool planPwmChannels(const std::vector<uint8_t>& boardPins, std::vector<ResolvedLight>& lights, String& error)
{
	#if ESP32_PWM_HAS_HIGH_SPEED_MODE
	constexpr unsigned bankCount = 2;
	#else
	constexpr unsigned bankCount = 1;
	#endif
	constexpr unsigned bankCapacity = ESP32_PWM_MAX_CHANNELS;
	std::vector<std::array<int, 5>> channelPinsByLight;
	channelPinsByLight.reserve(lights.size());
	for(const auto& light : lights) {
		channelPinsByLight.push_back(light.pins);
	}
	std::vector<PwmChannelPlanner::ChannelMap> mappings;
	const auto planStatus = PwmChannelPlanner::mapBoard(channelPinsByLight, boardPins, bankCapacity, bankCount, mappings);
	if(planStatus != PwmChannelPlanner::Status::Ok) {
		error = planStatus == PwmChannelPlanner::Status::CapacityExceeded ? F("PWM channel capacity exceeded")
															 : F("Light GPIO is not a unique board PWM output");
		return false;
	}
	for(std::size_t index = 0; index < lights.size(); ++index) {
		lights[index].channels = mappings[index];
	}
	return true;
}

template <typename Hardware>
bool loadBoardPwmPins(const Hardware& hardware, std::vector<uint8_t>& pins, String& error)
{
	const auto& configuration = hardware.configuration;
	const String boardId = configuration.getBoardId();
	if(!boardId.length()) {
		if(configuration.lights.getItemCount() == 0) return true;
		error = F("Select a board before configuring PWM lights");
		return false;
	}
	if(configuration.getSoc() != String(SOC)) {
		error = F("Selected PWM board SoC does not match this firmware");
		return false;
	}
	const auto* failure = PwmBoardProfile::load(configuration, pins);
	if(failure != nullptr) {
		error = failure;
		return false;
	}
	return true;
}

template <typename Hardware, typename PinDatabase>
bool validateBoardPwmPins(const Hardware& hardware, const PinDatabase& pinDatabase,
						 const std::vector<uint8_t>& pins, String& error)
{
	const auto& configuration = hardware.configuration;
	const String soc = configuration.getSoc();
	std::array<bool, 256> claimed{};
	auto reserve = [&](int pin) {
		if(pin >= 0 && pin < int(claimed.size())) claimed[pin] = true;
	};
	if(configuration.system.getClearConfigEnabled()) reserve(configuration.system.getClearConfigPin());
	for(auto button : configuration.buttons) reserve(button.getPin());
	for(auto bus : configuration.buses) {
		reserve(bus.getSda());
		reserve(bus.getScl());
	}
#if STATUS_DISPLAY
	reserve(STATUS_DISPLAY_SDA);
	reserve(STATUS_DISPLAY_SCL);
#endif
	for(auto pin : pins) {
		if(!claimSocPin(pinDatabase, soc, pin, F("light.pwm"), claimed)) {
			error = F("Board PWM output is unavailable or conflicts with an input/bus");
			return false;
		}
	}
	return true;
}
#endif

template <typename Color>
void configureLightColor(RGBWWLed& light, const Color& color)
{
	RGBWWLed::Guard guard;
	light.colorutils.setBrightnessCorrection(color.brightness.getRed(), color.brightness.getGreen(),
											color.brightness.getBlue(), color.brightness.getWw(), color.brightness.getCw());
	light.colorutils.setHSVcorrection(color.hsv.getRed(), color.hsv.getYellow(), color.hsv.getGreen(),
									 color.hsv.getCyan(), color.hsv.getBlue(), color.hsv.getMagenta());
	light.colorutils.setHSVmodel((RGBWW_HSVMODEL)color.hsv.getModel());
	light.colorutils.setWhiteTemperature(color.colortemp.getWw(), color.colortemp.getCw());
}
}

APPLedCtrl::~APPLedCtrl()
{
	shutdown();
	delete _stepSync;
	_stepSync = nullptr;
}

void APPLedCtrl::shutdown()
{
	if(_shutdown) return;
	_shutdown = true;
	_running = false;
	_reloadTimer.stop();
#ifdef ARCH_ESP32
	stopLightServices();
#else
	_ledTimer.stop();
#endif
	_reloadLifetime.reset();
	app.lights.clear();
#ifdef ARCH_ESP32
	for(auto& bank : _pwmResources.banks) bank.reset();
	_pwmResources.pins.clear();
#endif
}

bool APPLedCtrl::resolveInputs(HardwareInputs& inputs, String& error) const
{
	inputs = HardwareInputs{};
	AppConfig::Hardware hardware(*app.cfg);
	Pins::Root pinDatabase(*app.socPins);
	std::vector<ResolvedLight> lights;
	if(!resolveConfiguredLights(hardware, pinDatabase, String(SOC), lights, error)) {
		return false;
	}
	const auto& configuration = hardware.configuration;
	if(configuration.buttons.getItemCount() == 0 && configuration.buses.getItemCount() == 0 &&
	   !configuration.system.getClearConfigEnabled()) {
#if STATUS_DISPLAY
		inputs.i2cEnabled = true;
		inputs.sda = STATUS_DISPLAY_SDA;
		inputs.scl = STATUS_DISPLAY_SCL;
		inputs.frequency = 100000;
#endif
		return true;
	}
	const String soc = configuration.getSoc();
	auto resolveInput = [&](int gpio, bool activeLow, bool externalPullUp, bool externalPullDown, ConfiguredInput& input) {
		input.gpio = gpio;
		input.activeLow = activeLow;
		for(auto available : pinDatabase.availablePins) {
			if(available.getSoc() != soc) {
				continue;
			}
			for(auto capability : available.pins) {
				if(capability.getGpio() != gpio) {
					continue;
				}
				const uint8_t capabilities = capability.getCapability();
				if(!externalPullUp && !externalPullDown) {
					input.internalPullUp = activeLow && (capabilities & CAPA_PULL_UP);
					input.internalPullDown = !activeLow && (capabilities & CAPA_PULL_DOWN);
				}
				return true;
			}
		}
		return false;
	};
	if(configuration.system.getClearConfigEnabled()) {
		inputs.clear.id = F("clear_config");
		if(!resolveInput(configuration.system.getClearConfigPin(), configuration.system.getClearConfigActiveLow(),
					 configuration.system.getClearConfigExternalPullUp(),
					 configuration.system.getClearConfigExternalPullDown(), inputs.clear)) {
			error = F("Clear input is unavailable");
			return false;
		}
	}
	for(auto button : configuration.buttons) {
		if(!button.getEnabled()) {
			continue;
		}
		ConfiguredInput input;
		input.id = button.getId();
		input.debounceMs = button.getDebounceMs();
		if(!input.id.length() || std::any_of(inputs.buttons.begin(), inputs.buttons.end(), [&](const ConfiguredInput& other) {
			   return other.id == input.id;
		   }) || !resolveInput(button.getPin(), button.getActiveLow(), button.getExternalPullUp(),
								button.getExternalPullDown(), input)) {
			error = F("Duplicate or invalid configured button");
			return false;
		}
		inputs.buttons.push_back(std::move(input));
	}
	for(auto bus : configuration.buses) {
		if(!bus.getEnabled()) {
			continue;
		}
		if(inputs.i2cEnabled || bus.getType() != F("i2c") || !bus.getId().length() ||
		   bus.getFrequency() < 10000 || bus.getFrequency() > 400000) {
			error = F("Only one valid I2C bus may be enabled");
			return false;
		}
		inputs.i2cEnabled = true;
		inputs.sda = bus.getSda();
		inputs.scl = bus.getScl();
		inputs.frequency = bus.getFrequency();
	}
#if STATUS_DISPLAY
	if(!inputs.i2cEnabled) {
		inputs.i2cEnabled = true;
		inputs.sda = STATUS_DISPLAY_SDA;
		inputs.scl = STATUS_DISPLAY_SCL;
		inputs.frequency = 100000;
	}
	if(inputs.i2cEnabled && (inputs.sda != STATUS_DISPLAY_SDA || inputs.scl != STATUS_DISPLAY_SCL || inputs.frequency != 100000)) {
		error = F("I2C settings conflict with the compiled status display");
		return false;
	}
#endif
	return true;
}

void APPLedCtrl::init()
{
	delete _stepSync;
	_stepSync = new StepSync();
	// Retry a reload that was deferred because PWM callbacks were still in
	// flight. A short delay lets the fade worker dispatch its pending
	// notifications instead of re-entering the (expensive) reload path in a
	// tight self-requeue loop.
	_reloadTimer.initializeMs(25, reloadRetryCb, this);
	reconfigure();
	String error;
	if(!reload(error)) {
		cdebug_e(APPLEDCTRL, "Light initialization failed: %s", error.c_str());
	}
	if(!_watchingConfiguration) {
		_watchingConfiguration = true;
		std::weak_ptr<uint8_t> lifetime = _reloadLifetime;
		AppConfig::Hardware::onCommit(*app.cfg, [this, lifetime](AppConfig::HardwareUpdater) {
			if(!lifetime.expired()) {
				_reloadRetries = 0;
				requestReload();
			}
		});
	}
}

void APPLedCtrl::reloadRetryCb(void* arg)
{
	static_cast<APPLedCtrl*>(arg)->requestReload();
}

bool APPLedCtrl::hasPendingPwmCallbacks() const
{
#ifdef ARCH_ESP32
	for(const auto& bank : _pwmResources.banks) {
		if(bank && bank->hasPendingCallbacks()) {
			return true;
		}
	}
#endif
	return false;
}

String APPLedCtrl::configurationSignature() const
{
	AppConfig::Hardware hardware(*app.cfg);
	MemoryDataStream stream;
	hardware.configuration.exportToStream(ConfigDB::Json::format, stream);
	hardware.pwm.exportToStream(ConfigDB::Json::format, stream);
	return stream.readString(stream.available());
}

void APPLedCtrl::requestReload()
{
	if(_shutdown || _reloadQueued) {
		return;
	}
	_reloadQueued = true;
	std::weak_ptr<uint8_t> lifetime = _reloadLifetime;
	System.queueCallback([this, lifetime]() {
		CALLBACK_TIMING_SCOPE(timing, LightReload);
		if(lifetime.expired()) {
			return;
		}
		_reloadQueued = false;
		// While a fade or deferred notification is still in flight, retry
		// later without doing any of the expensive ConfigDB/signature work.
		// The previous immediate self-requeue churned the heap on every
		// iteration and could exhaust it before the callback ever cleared.
		if(hasPendingPwmCallbacks()) {
			if(++_reloadRetries <= 120) {
				_reloadTimer.startOnce();
			} else {
				_reloadRetries = 0;
				cdebug_e(APPLEDCTRL, "Light reload deferred too long (PWM callbacks pending)");
			}
			return;
		}
		if(configurationSignature() == _activeConfiguration) {
			return;
		}
		String error;
		if(!reload(error)) {
			if(error == F("PWM callbacks pending")) {
				// Race: callbacks became pending after the cheap check above.
				if(++_reloadRetries <= 120) {
					_reloadTimer.startOnce();
				} else {
					_reloadRetries = 0;
					cdebug_e(APPLEDCTRL, "Light reload deferred too long: %s", error.c_str());
				}
			} else {
				cdebug_e(APPLEDCTRL, "Light reload rejected: %s", error.c_str());
			}
		} else {
			_reloadRetries = 0;
			_reloadTimer.stop();
		}
	});
}

bool APPLedCtrl::reload(String& error)
{
	if(_shutdown) {
		error = F("LED controller is shut down");
		return false;
	}
	// Check this first: it is cheap, whereas signature/pin resolution below
	// performs substantial ConfigDB work. Doing that work on every deferred
	// retry churns the heap for no benefit.
	if(hasPendingPwmCallbacks()) {
		error = F("PWM callbacks pending");
		return false;
	}
	HardwareInputs inputs;
	if(!resolveInputs(inputs, error) || !app.validateHardwareInputs(inputs, error)) {
		return false;
	}
	AppConfig::Hardware hardware(*app.cfg);
	std::vector<ResolvedLight> resolved;
	Pins::Root pinDatabase(*app.socPins);
	if(!resolveConfiguredLights(hardware, pinDatabase, String(SOC), resolved, error)) {
		return false;
	}
#ifdef ARCH_ESP32
	std::array<Esp32HardwarePwm::Config, 2> bankConfigs;
	if(!makePwmBankConfigs(hardware.pwm, bankConfigs, error)) return false;
	MemoryDataStream pwmSignature;
	pwmSignature.print(hardware.configuration.getBoardId());
	pwmSignature.print('/');
	pwmSignature.print(hardware.configuration.getBoardRevision());
	pwmSignature.print('/');
	pwmSignature.print(hardware.configuration.getSoc());
	hardware.configuration.boardProfile.exportToStream(ConfigDB::Json::format, pwmSignature);
	hardware.pwm.exportToStream(ConfigDB::Json::format, pwmSignature);
	const String resourceConfiguration = pwmSignature.readString(pwmSignature.available());
	const bool replaceBanks = resourceConfiguration != _pwmResources.configuration;
	std::vector<uint8_t> boardPins = _pwmResources.pins;
	if(replaceBanks) {
		boardPins.clear();
		if(!loadBoardPwmPins(hardware, boardPins, error)) return false;
	}
	if(!validateBoardPwmPins(hardware, pinDatabase, boardPins, error)) return false;
	if(!planPwmChannels(boardPins, resolved, error)) {
		return false;
	}
#endif
	std::vector<VirtualLight> staged;
	std::vector<int> reusable(resolved.size(), -1);
	staged.reserve(resolved.size());
	for(size_t i = 0; i < resolved.size(); ++i) {
		const auto& light = resolved[i];
#ifdef ARCH_ESP32
		if(!replaceBanks) {
			for(size_t old = 0; old < app.lights.size(); ++old) {
				const auto& current = app.lights[old];
				if(current.id != light.id || current.led->getLightType() != light.type) continue;
				const auto& bindings = current.led->getPwmOutput()->getChannels();
				bool matches = true;
				for(size_t channel = 0; channel < bindings.size(); ++channel) {
					const auto& mapped = light.channels[channel];
					auto* bank = mapped.bank < 0 ? nullptr : _pwmResources.banks[mapped.bank].get();
					matches &= bindings[channel].bank == bank &&
							   (bank == nullptr || bindings[channel].channel == mapped.channel);
				}
				if(matches) reusable[i] = old;
				break;
			}
		}
#endif
		std::unique_ptr<RGBWWLed> instance;
		if(reusable[i] < 0) {
			instance.reset(new RGBWWLed());
		}
		if(reusable[i] < 0 && !instance) {
			error = F("Unable to allocate virtual light");
			return false;
		}
		staged.push_back({light.id, light.name, std::move(instance), light.index, light.isDefault});
	}
#ifdef ARCH_ESP32
	stopLightServices();
#else
	_ledTimer.stop();
#endif
	auto finish = [&](bool success) {
#ifdef ARCH_ESP32
		if(_running && !startLightServices()) {
			_running = false;
			error = F("Unable to start LED animation service");
			return false;
		}
#else
		if(_running) _ledTimer.start();
#endif
		return success;
	};
	auto failedActivation = [&]() {
		// After detaching outputs there is no rollback: expose a safe, empty light set.
		staged.clear();
		app.lights.clear();
#ifdef ARCH_ESP32
		for(auto& bank : _pwmResources.banks) bank.reset();
		_pwmResources.pins.clear();
		_pwmResources.configuration = String();
#endif
		_activeConfiguration = String();
		app.eventserver.publishLightsChanged();
		cdebug_e(APPLEDCTRL, "PWM activation failed; all lights detached: %s", error.c_str());
		return finish(false);
	};
	for(size_t old = 0; old < app.lights.size(); ++old) {
		if(std::find(reusable.begin(), reusable.end(), int(old)) == reusable.end()) {
#ifndef ARCH_ESP32
			app.lights[old].led->clearAnimationQueue();
			app.lights[old].led->getPwmOutput()->setOutput(0, 0, 0, 0, 0);
#endif
			app.lights[old].led.reset();
		}
	}
#ifdef ARCH_ESP32
	if(replaceBanks) {
		for(auto& bank : _pwmResources.banks) bank.reset();
	}
#endif
	if(!app.configureHardwareInputs(error)) {
		return failedActivation();
	}
#ifdef ARCH_ESP32
	if(replaceBanks) {
		for(size_t bank = 0; bank < _pwmResources.banks.size(); ++bank) {
			const size_t first = bank * ESP32_PWM_MAX_CHANNELS;
			if(first >= boardPins.size()) break;
			const size_t end = std::min(first + ESP32_PWM_MAX_CHANNELS, boardPins.size());
			std::vector<uint8_t> pins(boardPins.begin() + first, boardPins.begin() + end);
			_pwmResources.banks[bank].reset(new Esp32HardwarePwm(pins, bankConfigs[bank]));
			if(!_pwmResources.banks[bank] || !_pwmResources.banks[bank]->isInitialized()) {
				error = F("Unable to initialize board PWM bank");
				return failedActivation();
			}
		}
		_pwmResources.pins = boardPins;
		_pwmResources.configuration = resourceConfiguration;
	}
	// Advertise the full useful RAW bit width: LEDC integer duty resolution
	// plus the hardware dither bits, capped by the 16-bit output pipeline.
	RGBWWRawRange::setBitWidth(std::min<int>(int(bankConfigs[0].timer.resolution) + Esp32HardwarePwm::DitherBits,
										 RGBWWRawRange::MAX_BITS));
#endif
	for(unsigned index = 0; index < resolved.size(); ++index) {
		if(reusable[index] >= 0) {
			staged[index].led = std::move(app.lights[reusable[index]].led);
			continue;
		}
		const auto& light = resolved[index];
#ifdef ARCH_ESP32
		RGBWWPwmChannels bindings{};
		for(size_t channel = 0; channel < bindings.size(); ++channel) {
			const auto& mapped = light.channels[channel];
			if(mapped.bank >= 0) bindings[channel] = {_pwmResources.banks[mapped.bank].get(), mapped.channel};
		}
		if(!staged[index].led->init(light.type, bindings)) {
			error = F("Unable to bind virtual light to board PWM channels");
			return failedActivation();
		}
#else
		const auto& pins = light.pins;
		staged[index].led->init(pins[0], pins[1], pins[2], pins[3], pins[4], light.type, PWM_FREQUENCY);
#endif
	}
	app.lights.swap(staged);
	staged.clear();
	setup();
	_activeConfiguration = configurationSignature();
	app.eventserver.publishLightsChanged();
	cdebug_i(APPLEDCTRL, "Initialized %u virtual lights", unsigned(app.lights.size()));
	return finish(true);
}


/**
 * @brief read local configuration from ConfigDB
 *
 */
void APPLedCtrl::reconfigure()
{
	cdebug_i(APPLEDCTRL, "APPLedCtrl::reconfigure: " ANSI_COLOR_BLUE "APPLedCtrl::reconfigure" ANSI_COLOR_RESET);
	{
		AppConfig::Sync sync(*app.cfg);
		clockMaster = sync.getClockMasterEnabled();
		clockMasterInterval = sync.getClockMasterInterval();
		colorMaster = sync.getColorMasterEnabled();
		colorMasterInterval = sync.getColorMasterIntervalMs();

	} // end AppConfig::Sync context
	{
		AppConfig::Root config(*app.cfg);
		transFinInterval = config.events.getTransFinIntervalMs();
		colorMinInterval = config.events.getColorMinIntervalMs();
	} //close configdb root context
	{
		AppConfig::Color color(*app.cfg);
		startupColorLast = (color.getStartupColor() == "last");
	} //close configdb context for color
}
/**
 * @brief Initializes the LED controller.
 *
 * This function sets up the LED controller by configuring the brightness correction,
 * HSV correction, color mode, HSV model, and white temperature based on the
 * configuration settings stored in the `app` object.
 */
void APPLedCtrl::setup()
{
	AppConfig::Hardware hardware(*app.cfg);
	for(auto configured : hardware.configuration.lights) {
		for(auto& light : app.lights) {
			if(light.id == configured.getId()) {
				configureLightColor(*light.led, configured.color);
				break;
			}
		}
	}
}

/**
 * @brief Publishes the current state of the LED controller to the event server.
 *
 * This function checks if the event server is enabled and updates the clients accordingly.
 * It publishes the current output and color information to the event server.
 */
void APPLedCtrl::publishToEventServer()
{
	if(!app.eventserver.isEnabled()) {
		cdebug_i(APPLEDCTRL, "APPLedCtrl::publishToEventServer: " ANSI_COLOR_BLUE "APPLEDCtrl - eventserver is disabled" ANSI_COLOR_RESET);
		return;
	}
	HSVCT currentHsv;
	const HSVCT* pHsv = nullptr;
	if(_mode == ColorMode::Hsv) {
		currentHsv = getCurrentColor();
		pHsv = &currentHsv;
	}

	app.eventserver.publishCurrentState(getCurrentOutput(), pHsv);
}

/**
 * @brief Publishes the current LED color or output to MQTT.
 *
 * This function is responsible for publishing the current LED color or output to MQTT.
 * It checks if the color master is enabled and based on the current color mode, it publishes
 * the corresponding data to the MQTT broker.
 *
 * @note This function does nothing if the color master is disabled.
 */
void APPLedCtrl::publishToMqtt(const RGBWWLed& light, uint16_t index)
{
	bool mqttEnabled;
	{
		AppConfig::Network network(*app.cfg);
		mqttEnabled = network.mqtt.getEnabled();
	}
	if(mqttEnabled) {
		if(colorMaster) {
			switch(light.getMode()) {
			case ColorMode::Hsv:
				app.mqttclient.publishCurrentHsv(light, index);
				break;
			case ColorMode::Raw:
				app.mqttclient.publishCurrentRaw(light, index);
				break;
			}
		}
	}
}

void APPLedCtrl::updateLedCb(void* pTimerArg)
{
	APPLedCtrl* pThis = static_cast<APPLedCtrl*>(pTimerArg);
	pThis->updateLed();
}

/**
 * @brief Updates the LED state and performs various actions based on the configuration settings.
 *
 * This function is responsible for updating the LED state and performing actions such as publishing clock values,
 * publishing to MQTT, checking for stable color state, and publishing finished step animations.
 * The function takes into account the configuration settings for synchronization, events, and intervals.
 * It also checks if the animation has finished and if the color or transition interval has elapsed.
 *
 * @note This function relies on the configuration settings provided by the `app` object.
 */
void APPLedCtrl::updateLed()
{
	CALLBACK_TIMING_SCOPE(timing, LedUpdate);
#ifdef ARCH_ESP32
	if(!_running || _shutdown) return;
	uint32_t advancedSteps = app.lights.empty() ? 1 : 0;
#else
	uint32_t advancedSteps = 1;
#endif
	bool animFinished = false;
	bool defaultFinished = false;
	VirtualLight* defaultLight = nullptr;
	for(auto& light : app.lights) {
#ifndef ARCH_ESP32
		CALLBACK_TIMING_SCOPE(showTiming, LightShow);
#endif
		const bool finished = light.led->show();
#ifdef ARCH_ESP32
		const uint32_t servicedSteps = light.led->takeServiceSteps();
		if(&light == &app.lights.front()) advancedSteps = servicedSteps;
#endif
		FADE_TIMING_LIGHT(light.index,
			const auto& raw = light.led->getCurrentOutput();
			const auto& hsv = light.led->getCurrentColor();
			const bool isHsv = light.led->getMode() == RGBWWLed::ColorMode::Hsv;
			FadeTiming::record(FadeTiming::Event::State, light.index, isHsv ? hsv.v : raw.ww,
							  (finished ? 0x80000000u : 0) | (isHsv ? uint32_t(hsv.ct) : uint32_t(raw.cw)));
		);
		animFinished |= finished;
		if(light.isDefault) {
			defaultLight = &light;
			defaultFinished = finished;
		}
	}
	// Only cheap trigger decisions happen here; JSON construction and sends run in
	// later dispatcher events (publishDeferred) so they cannot stretch the fade tick.
	uint8_t publish = 0;
	if(!app.lights.empty() && app.eventserver.hasLightSubscribers()) {
		publish |= PublishLightState;
	}
	_stepCounter += advancedSteps;
	const uint32_t clockInterval = std::max(clockMasterInterval, uint32_t(1));
	if(clockMaster && (advancedSteps >= clockInterval || _stepCounter % clockInterval < advancedSteps)) {
		_pendingClockSteps = _stepCounter;
		publish |= PublishClock;
	}

	const static uint32_t stepLenMs = 1000 / RGBWW_UPDATEFREQUENCY;
	if(defaultLight != nullptr && colorMaster &&
	   (defaultFinished || colorMasterInterval == 0 || uint64_t(stepLenMs) * advancedSteps >= colorMasterInterval ||
	    ((stepLenMs * _stepCounter) % colorMasterInterval) < uint64_t(stepLenMs) * advancedSteps)) {
		publish |= PublishMqttColor;
	}
	if(defaultLight != nullptr && colorMasterInterval >= 0 &&
	   (animFinished || colorMasterInterval == 0 || uint64_t(stepLenMs) * advancedSteps >= colorMasterInterval ||
	    ((stepLenMs * _stepCounter) % colorMasterInterval) < uint64_t(stepLenMs) * advancedSteps)) {
		const uint32_t now = millis();
		if(now - _lastColorEvent >= static_cast<uint32_t>(colorMinInterval)) {
			_lastColorEvent = now;
			publish |= PublishCurrentState;
		}
	}
	schedulePublish(publish);
}

void APPLedCtrl::schedulePublish(uint8_t flags)
{
	_pendingPublish |= flags;
	if(_pendingPublish == 0 || _publishQueued) {
		return;
	}
	// On failure the flags stay pending and the next tick retries.
	_publishQueued = System.queueCallback(APPLedCtrl::publishDeferredCb, this);
}

void APPLedCtrl::publishDeferredCb(void* param)
{
	static_cast<APPLedCtrl*>(param)->publishDeferred();
}

/**
 * @brief Builds and sends one pending state message, then requeues itself if more is pending.
 *
 * Messages are coalesced: a pending message always reports the light's latest state.
 * A callback queued from here runs in a later dispatcher batch, so LED ticks can interleave.
 */
void APPLedCtrl::publishDeferred()
{
	_publishQueued = false;
	if(_shutdown) {
		_pendingPublish = 0;
		return;
	}
	CALLBACK_TIMING_SCOPE(timing, StatePublish);
	VirtualLight* defaultLight = nullptr;
	for(auto& light : app.lights) {
		if(light.isDefault) {
			defaultLight = &light;
			break;
		}
	}
	if(_pendingPublish & PublishClock) {
		_pendingPublish &= ~PublishClock;
		app.mqttclient.publishClock(_pendingClockSteps);
	} else if(_pendingPublish & PublishMqttColor) {
		_pendingPublish &= ~PublishMqttColor;
		if(defaultLight != nullptr) {
			publishToMqtt(*defaultLight->led, defaultLight->index);
		}
	} else if(_pendingPublish & PublishCurrentState) {
		_pendingPublish &= ~PublishCurrentState;
		if(defaultLight != nullptr) {
			HSVCT currentHsv;
			const HSVCT* hsv = nullptr;
			if(defaultLight->led->getMode() == RGBWWLed::ColorMode::Hsv) {
				currentHsv = defaultLight->led->getCurrentColor();
				hsv = &currentHsv;
			}
			app.eventserver.publishCurrentState(defaultLight->led->getCurrentOutput(), hsv);
		}
	} else if(_pendingPublish & PublishLightState) {
		_pendingPublish &= ~PublishLightState;
		for(size_t count = 0; count < app.lights.size(); ++count) {
			const size_t index = _nextLightEvent++ % app.lights.size();
			if(app.eventserver.publishLightState(app.lights[index])) {
				break;
			}
		}
	}
	schedulePublish(0);
}

/**
 * @brief Checks if the current color state is stable and saves it if necessary.
 *
 * This function checks if the current color state is stable by comparing it with the previous color state.
 * If the current color state is the same as the previous color state, the number of stable color steps is incremented.
 * If the current color state is different from the previous color state, the previous color state is updated and the number of stable color steps is reset.
 * If the number of stable color steps reaches a certain threshold, the current color state is saved.
 */
void APPLedCtrl::checkStableColorState()
{
	if(!startupColorLast)
		return;

	if(_prevColor == getCurrentColor()) {
		++_numStableColorSteps;
	} else {
		_prevColor = getCurrentColor();
		_numStableColorSteps = 0;
	}

	// save if color was stable for _saveAfterStableColorMs
	if(abs(_saveAfterStableColorMs - (_numStableColorSteps * RGBWW_MINTIMEDIFF)) <= (uint32_t)(RGBWW_MINTIMEDIFF / 2))
		colorSave();
}

/**
 * @brief Publishes the finished step animations.
 *
 * This function publishes the finished step animations to the MQTT client and event server.
 * It iterates through the list of step animations and publishes each animation's name and requeued status.
 * After publishing, the list of step animations is cleared.
 */
void APPLedCtrl::publishFinishedStepAnimations()
{
	for(unsigned int i = 0; i < _stepFinishedAnimations.count(); i++) {
		const String& name = _stepFinishedAnimations.keyAt(i);
		const bool requeued = _stepFinishedAnimations.valueAt(i);
		app.mqttclient.publishTransitionFinished(name, requeued);
		app.eventserver.publishTransitionFinished(name, requeued);
	}
	_stepFinishedAnimations.clear();
}

/**
 * @brief Resets the master clock and updates the timer interval.
 *
 * This function is called when the master clock is reset. It resets the step synchronization
 * and updates the timer interval accordingly. After updating the timer interval, it publishes
 * the status.
 */
void APPLedCtrl::onMasterClockReset()
{
	_timerInterval = _stepSync->reset();
#ifdef ARCH_ESP32
	{
		RGBWWLed::Guard guard;
		for(auto& light : app.lights) light.led->setServiceIntervalUs(_timerInterval);
	}
	_idleClockTimer.setIntervalUs(_timerInterval);
#endif
	publishStatus();
}

/**
 * @brief Handles the master clock event and updates the timer interval for LED control.
 *
 * This function is called when the master clock event occurs. It calculates the new timer interval
 * based on the current step counter and the number of steps in the master clock. The timer interval
 * is then limited to ensure it falls within a safe range. Finally, the timer interval is set and the
 * status is published.
 *
 * @param stepsMaster The number of steps in the master clock.
 */
void APPLedCtrl::onMasterClock(uint32_t stepsMaster)
{
	_timerInterval = _stepSync->onMasterClock(_stepCounter, stepsMaster);

	// limit interval to sane values (just for safety)
	_timerInterval = std::min(std::max(_timerInterval, static_cast<uint32_t>(RGBWW_MINTIMEDIFF_US / 2u)),
							  static_cast<uint32_t>(RGBWW_MINTIMEDIFF_US * 1.5));
#ifdef ARCH_ESP32
	{
		RGBWWLed::Guard guard;
		for(auto& light : app.lights) light.led->setServiceIntervalUs(_timerInterval);
	}
	_idleClockTimer.setIntervalUs(_timerInterval);
#else
	_ledTimer.setIntervalUs(_timerInterval);
#endif
	publishStatus();
}

void APPLedCtrl::publishStatus()
{
	app.eventserver.publishClockSlaveStatus(_stepSync->getCatchupOffset(), _timerInterval);
	app.mqttclient.publishClockSlaveOffset(_stepSync->getCatchupOffset());
	app.mqttclient.publishClockInterval(_timerInterval);
}

void APPLedCtrl::start()
{
	if(_shutdown) return;
	_running = true;
	cdebug_i(APPLEDCTRL, "APPLedCtrl::start: " ANSI_COLOR_BLUE "APPLedCtrl::start" ANSI_COLOR_RESET);

#ifdef ARCH_ESP32
	if(!startLightServices()) _running = false;
#else
	_ledTimer.setCallback(APPLedCtrl::updateLedCb, this);
	_ledTimer.setIntervalMs(_timerInterval);
	cdebug_i(APPLEDCTRL, "APPLedCtrl::start: " ANSI_COLOR_BLUE "_timerInterval" ANSI_COLOR_RESET, _timerInterval);
	// Periodic, so dispatch latency delays a step without shifting later steps.
	_ledTimer.start();
#endif
}

void APPLedCtrl::stop()
{
	_running = false;
	cdebug_i(APPLEDCTRL, "APPLedCtrl::stop: " ANSI_COLOR_BLUE "APPLedCtrl::stop" ANSI_COLOR_RESET);
#ifdef ARCH_ESP32
	stopLightServices();
#else
	_ledTimer.stop();
#endif
}

#ifdef ARCH_ESP32
bool APPLedCtrl::startLightServices()
{
	RGBWWLed::Guard guard;
	if(app.lights.empty()) {
		_idleClockTimer.setCallback(APPLedCtrl::updateLedCb, this);
		_idleClockTimer.setIntervalUs(_timerInterval);
		_idleClockTimer.start();
		return true;
	}
	_idleClockTimer.stop();
	for(size_t i = 0; i < app.lights.size(); ++i) {
		auto& light = *app.lights[i].led;
		if(!light.setServiceIntervalUs(_timerInterval) ||
		   !light.startService(i == 0 ? APPLedCtrl::updateLedCb : nullptr, this)) {
			cdebug_e(APPLEDCTRL, "Unable to start RGBWWLed animation worker");
			stopLightServices();
			return false;
		}
	}
	return true;
}

void APPLedCtrl::stopLightServices()
{
	RGBWWLed::Guard guard;
	_idleClockTimer.stop();
	if(!app.lights.empty()) _stepCounter += app.lights.front().led->takeServiceSteps();
	for(auto& light : app.lights) {
		if(light.led) light.led->stopService();
	}
}
#endif

void APPLedCtrl::colorSave()
{
	AppData::Root data(*app.data);
	{
		auto update = data.update();
		float h, s, v;
		int ct;
		HSVCT c = app.rgbwwctrl.getCurrentColor();
		c.asRadian(h, s, v, ct);
		cdebug_i(APPLEDCTRL, "APPLedCtrl::colorSave: " ANSI_COLOR_BLUE "saving color H: " ANSI_COLOR_CYAN "%f" ANSI_COLOR_BLUE " | S: " ANSI_COLOR_CYAN "%f" ANSI_COLOR_BLUE " | V: " ANSI_COLOR_CYAN "%f" ANSI_COLOR_BLUE " | CT: " ANSI_COLOR_CYAN "%f" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, h, s, v, ct);
		update.lastColor.setH(h);
		update.lastColor.setS(s);
		update.lastColor.setV(v);
		update.lastColor.setCt(ct);
	}
}

void APPLedCtrl::colorReset()
{
	cdebug_i(APPLEDCTRL, "APPLedCtrl::colorReset: " ANSI_COLOR_BLUE "APPLedCtrl::colorReset" ANSI_COLOR_RESET);
	AppData::Root data(*app.data);
	{
		auto update = data.update();
		update.lastColor.setH(0);
		update.lastColor.setS(0);
		update.lastColor.setV(0);
		update.lastColor.setCt(0);
	}
}

void APPLedCtrl::onAnimationFinished(const String& name, bool requeued)
{
	cdebug_d(APPLEDCTRL, "APPLedCtrl::onAnimationFinished: " "%s", name.c_str());

	if(name.length() > 0) {
		_stepFinishedAnimations[name] = requeued;
	}
}

void APPLedCtrl::toggle()
{
	static const int toggleFadeTime = 300;
	switch(_mode) {
	case ColorMode::Hsv: {
		HSVCT current = getCurrentColor();
		if(current.v > 0) {
			cdebug_d(APPLEDCTRL, "APPLedCtrl::toggle: " "off");
			_lastHsvct = current;
			current.v = 0;
			fadeHSV(_lastHsvct, current, toggleFadeTime);
		} else {
			cdebug_d(APPLEDCTRL, "APPLedCtrl::toggle: " "on");
			if(_lastHsvct.v == 0)
				_lastHsvct.v = 100; // we were off before but force some light
			fadeHSV(current, _lastHsvct, toggleFadeTime);
		}
		break;
	}
	case ColorMode::Raw: {
		ChannelOutput current = getCurrentOutput();
		if(current.isOn()) {
			cdebug_d(APPLEDCTRL, "APPLedCtrl::toggle: " "off");
			_lastOutput = current;
			current.r = current.g = current.b = 0;
			current.ww = current.cw = 0;
			fadeRAW(_lastOutput, current, toggleFadeTime);
		} else {
			cdebug_d(APPLEDCTRL, "APPLedCtrl::toggle: " "on");
			if(!_lastOutput.isOn())
				_lastOutput.r = _lastOutput.g = _lastOutput.b = _lastOutput.cw = _lastOutput.ww =
					RGBWWRawRange::maxValue(); // was off before but force light

			fadeRAW(current, _lastOutput, toggleFadeTime);
		}
	}
	}
}


// SetOn/SetOff implementation (refactored to use plain arguments)
void APPLedCtrl::setOn(const RGBWWLed::ChannelList& channels, int direction, const RampTimeOrSpeed& ramp, QueuePolicy queue, bool requeue, const String& name)
{
	switch(_mode) {
	case ColorMode::Hsv: {
		HSVCT current = getCurrentColor();
		HSVCT target = _lastHsvct;
		// If v==0, restore last nonzero HSV (toggle logic)
		if (target.v == 0)
			target.v = 100; // fallback if last was off
		// For HSV mode, direction/ramp/queue/requeue/name are used, but channels are ignored
		fadeHSV(current, target, ramp, direction, queue, requeue, name);
		break;
	}
	case ColorMode::Raw: {
		ChannelOutput current = getCurrentOutput();
		ChannelOutput target = current;
		const int rawOn = RGBWWRawRange::maxValue();
		// If channels specified, only set those to full scale, else all
		if (!channels.isEmpty()) {
			for (auto ch : channels) {
				switch (ch) {
					case CtrlChannel::Red: target.r = rawOn; break;
					case CtrlChannel::Green: target.g = rawOn; break;
					case CtrlChannel::Blue: target.b = rawOn; break;
					case CtrlChannel::WarmWhite: target.ww = rawOn; break;
					case CtrlChannel::ColdWhite: target.cw = rawOn; break;
					default: break;
				}
			}
		} else {
			target.r = target.g = target.b = target.cw = target.ww = rawOn;
		}
		fadeRAW(current, target, ramp, queue, requeue, name);
		break;
	}
	default:
		break;
	}
}

void APPLedCtrl::setOff(const RGBWWLed::ChannelList& channels, int direction, const RampTimeOrSpeed& ramp, QueuePolicy queue, bool requeue, const String& name)
{
    switch(_mode) {
    case ColorMode::Hsv: {
        HSVCT current = getCurrentColor();
        HSVCT target = current;
		_lastHsvct = current; // save current before turning off
        target.v = 0;
        fadeHSV(current, target, ramp, direction, queue, requeue, name);
        break;
    }
    case ColorMode::Raw: {
        ChannelOutput current = getCurrentOutput();
        ChannelOutput target = current;
        if (!channels.isEmpty()) {
            for (auto ch : channels) {
                switch (ch) {
                    case CtrlChannel::Red: target.r = 0; break;
                    case CtrlChannel::Green: target.g = 0; break;
                    case CtrlChannel::Blue: target.b = 0; break;
                    case CtrlChannel::WarmWhite: target.ww = 0; break;
                    case CtrlChannel::ColdWhite: target.cw = 0; break;
                    default: break;
                }
            }
        } else {
            target.r = target.g = target.b = target.cw = target.ww = 0;
        }
        fadeRAW(current, target, ramp, queue, requeue, name);
        break;
    }
    default:
        break;
    }
}