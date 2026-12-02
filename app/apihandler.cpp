#include <apihandler.h>

#include <application.h>
#include <ArduinoJson.h>
#include <BufferInputStream.h>
#include <Data/Stream/MemoryDataStream.h>
#include <cstring>
#if defined(ARCH_HOST) && !defined(SMING_RELEASE)
#include <cstdlib>
#include <cstdio>
#include <malloc_count.h>
#endif

// Stringify an integer macro so it can be embedded in a compile-time JSON literal.
#ifndef RGBWW_STRINGIFY
#define RGBWW_STRINGIFY_(x) #x
#define RGBWW_STRINGIFY(x) RGBWW_STRINGIFY_(x)
#endif

#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
extern "C" {
#include <lwip/tcp.h>
}
#endif

#define NO_INLINE __attribute__((noinline))

namespace {
bool wrapRawUnion(JsonObject object, bool& changed)
{
	JsonVariant raw = object[F("raw")];
	if(raw.is<JsonObject>()) {
		JsonObject named = raw.as<JsonObject>();
		if(!named.containsKey(F("named")) && !named.containsKey(F("indexed"))) {
			StaticJsonDocument<512> copy;
			copy.set(named);
			if(copy.overflowed()) {
				return false;
			}
			raw.clear();
			JsonObject variant = raw.to<JsonObject>();
			variant[F("named")].set(copy.as<JsonObjectConst>());
			changed = true;
		}
	} else if(raw.is<JsonArray>()) {
		StaticJsonDocument<512> copy;
		copy.set(raw.as<JsonArray>());
		if(copy.overflowed()) {
			return false;
		}
		raw.clear();
		JsonObject variant = raw.to<JsonObject>();
		variant[F("indexed")].set(copy.as<JsonArrayConst>());
		changed = true;
	}

	JsonArray commands = object[F("cmds")].as<JsonArray>();
	for(JsonVariant command : commands) {
		if(command.is<JsonObject>() && !wrapRawUnion(command.as<JsonObject>(), changed)) {
			return false;
		}
	}
	return true;
}

bool normalizeRawUnion(String& json, bool rpcEnvelope, String& errorMsg)
{
	if(json.indexOf(F("\"raw\"")) < 0) {
		return true;
	}
	constexpr size_t maxCapacity = 4096;
	size_t capacity = json.length() + 256;
	if(capacity > maxCapacity) {
		capacity = maxCapacity;
	}
	while(true) {
		DynamicJsonDocument document(capacity);
		if(document.capacity() == 0) {
			errorMsg = F("Not enough memory to normalize JSON request");
			return false;
		}
		const auto result = deserializeJson(document, json);
		if(result && result != DeserializationError::NoMemory) {
			errorMsg = F("Invalid JSON: malformed JSON payload");
			return false;
		}
		if(!result) {
			JsonObject root = document.as<JsonObject>();
			JsonObject fields = rpcEnvelope ? root[F("params")].as<JsonObject>() : root;
			if(fields.isNull()) {
				return true;
			}
			bool changed = false;
			if(!wrapRawUnion(fields, changed)) {
				errorMsg = F("Raw channel payload exceeds normalization capacity");
				return false;
			}
			if(!document.overflowed()) {
				if(changed) {
					String normalized;
					normalized.reserve(json.length() + 32);
					if(serializeJson(document, normalized) == 0) {
						errorMsg = F("Unable to serialize normalized JSON");
						return false;
					}
					json = std::move(normalized);
				}
				return true;
			}
		}
		if(capacity == maxCapacity) {
			errorMsg = F("JSON request exceeds normalization capacity");
			return false;
		}
		capacity *= 2;
		if(capacity > maxCapacity) {
			capacity = maxCapacity;
		}
	}
}

#if defined(ARCH_HOST) && !defined(SMING_RELEASE)
constexpr size_t HEAP_TEST_ALLOCATION_COUNT = 32;
constexpr size_t HEAP_TEST_MAX_ALLOCATION = 64 * 1024;

struct HeapTestAllocation {
	void* address{};
	size_t size{};
};

std::array<HeapTestAllocation, HEAP_TEST_ALLOCATION_COUNT> heapTestAllocations{};
#endif

enum class CommandMethodId : uint8_t {
	Unknown,
	Color,
	Stop,
	Skip,
	Pause,
	Continue,
	Blink,
	Toggle,
	Direct,
	SetOn,
	SetOff,
	ScanNetworks,
	System,
	WebappCheck,
};

enum class DataMethodId : uint8_t {
	Unknown,
	Info,
	Color,
	Networks,
	Hosts,
	Config,
};

CommandMethodId getCommandMethodId(const char* method)
{
	if (method == nullptr || method[0] == '\0') {
		return CommandMethodId::Unknown;
	}

	struct CommandMapping {
		PGM_P name;
		CommandMethodId id;
	};

	static const char s_color[] PROGMEM = "color";
	static const char s_stop[] PROGMEM = "stop";
	static const char s_skip[] PROGMEM = "skip";
	static const char s_pause[] PROGMEM = "pause";
	static const char s_continue[] PROGMEM = "continue";
	static const char s_blink[] PROGMEM = "blink";
	static const char s_toggle[] PROGMEM = "toggle";
	static const char s_direct[] PROGMEM = "direct";
	static const char s_setOn[] PROGMEM = "setOn";
	static const char s_on[] PROGMEM = "on";
	static const char s_setOff[] PROGMEM = "setOff";
	static const char s_off[] PROGMEM = "off";
	static const char s_scan[] PROGMEM = "scan_networks";
	static const char s_system[] PROGMEM = "system";
	static const char s_webapp[] PROGMEM = "webapp_check";

	static const CommandMapping commands[] PROGMEM = {
		{ s_color,    CommandMethodId::Color },
		{ s_stop,     CommandMethodId::Stop },
		{ s_skip,     CommandMethodId::Skip },
		{ s_pause,    CommandMethodId::Pause },
		{ s_continue, CommandMethodId::Continue },
		{ s_blink,    CommandMethodId::Blink },
		{ s_toggle,   CommandMethodId::Toggle },
		{ s_direct,   CommandMethodId::Direct },
		{ s_setOn,    CommandMethodId::SetOn },
		{ s_on,       CommandMethodId::SetOn },
		{ s_setOff,   CommandMethodId::SetOff },
		{ s_off,      CommandMethodId::SetOff },
		{ s_scan,     CommandMethodId::ScanNetworks },
		{ s_system,   CommandMethodId::System },
		{ s_webapp,   CommandMethodId::WebappCheck },
	};

	for (size_t i = 0; i < ARRAY_SIZE(commands); ++i) {
		PGM_P pName = reinterpret_cast<PGM_P>(pgm_read_ptr(&commands[i].name));
		if (strcmp_P(method, pName) == 0) {
			return static_cast<CommandMethodId>(pgm_read_byte(&commands[i].id));
		}
	}

	return CommandMethodId::Unknown;
}

DataMethodId getDataMethodId(const char* method)
{
	if (method == nullptr || method[0] == '\0') {
		return DataMethodId::Unknown;
	}

	struct DataMapping {
		PGM_P name;
		DataMethodId id;
	};

	static const char s_info[] PROGMEM = "info";
	static const char s_getInfo[] PROGMEM = "getInfo";
	static const char s_color[] PROGMEM = "color";
	static const char s_getColor[] PROGMEM = "getColor";
	static const char s_networks[] PROGMEM = "networks";
	static const char s_getNetworks[] PROGMEM = "getNetworks";
	static const char s_hosts[] PROGMEM = "hosts";
	static const char s_getHosts[] PROGMEM = "getHosts";
	static const char s_config[] PROGMEM = "config";
	static const char s_getConfig[] PROGMEM = "getConfig";

	static const DataMapping methods[] PROGMEM = {
		{ s_info,        DataMethodId::Info },
		{ s_getInfo,     DataMethodId::Info },
		{ s_color,       DataMethodId::Color },
		{ s_getColor,    DataMethodId::Color },
		{ s_networks,    DataMethodId::Networks },
		{ s_getNetworks, DataMethodId::Networks },
		{ s_hosts,       DataMethodId::Hosts },
		{ s_getHosts,    DataMethodId::Hosts },
		{ s_config,      DataMethodId::Config },
		{ s_getConfig,   DataMethodId::Config },
	};

	for (size_t i = 0; i < ARRAY_SIZE(methods); ++i) {
		PGM_P pName = reinterpret_cast<PGM_P>(pgm_read_ptr(&methods[i].name));
		if (strcmp_P(method, pName) == 0) {
			return static_cast<DataMethodId>(pgm_read_byte(&methods[i].id));
		}
	}

	return DataMethodId::Unknown;
}

bool isPrintableSsid(const String& str)
{
	for(unsigned int i = 0; i < str.length(); ++i) {
		if(str[i] < 0x20) {
			return false;
		}
	}
	return true;
}

} // namespace

bool Api::dispatchCommand(const String& method, const JsonObject& params, String& errorMsg, bool relay)
{
	return dispatchCommand(method.c_str(), params, errorMsg, relay);
}

bool Api::dispatchCommand(const char* method, const JsonObject& params, String& errorMsg, bool relay)
{
	const char* methodName = (method != nullptr) ? method : "";
	cdebug_i(API, "Api::dispatchCommand: " ANSI_COLOR_BLUE "method=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, methodName);

	switch(getCommandMethodId(method)) {
	case CommandMethodId::Color:
		return app.jsonproc.onColor(params, errorMsg, relay);
	case CommandMethodId::Stop:
		return app.jsonproc.onStop(params, errorMsg, relay);
	case CommandMethodId::Skip:
		return app.jsonproc.onSkip(params, errorMsg, relay);
	case CommandMethodId::Pause:
		return app.jsonproc.onPause(params, errorMsg, relay);
	case CommandMethodId::Continue:
		return app.jsonproc.onContinue(params, errorMsg, relay);
	case CommandMethodId::Blink:
		return app.jsonproc.onBlink(params, errorMsg, relay);
	case CommandMethodId::Toggle:
		return app.jsonproc.onToggle(params, errorMsg, relay);
	case CommandMethodId::Direct:
		return app.jsonproc.onDirect(params, errorMsg, relay);
	case CommandMethodId::SetOn:
		return app.jsonproc.onSetOn(params, errorMsg, relay);
	case CommandMethodId::SetOff:
		return app.jsonproc.onSetOff(params, errorMsg, relay);
	case CommandMethodId::ScanNetworks:
		if(!app.network.isScanning()) {
			app.network.scan(false);
		}
		return true;
	case CommandMethodId::System: {
		String cmd = params[F("cmd")] | String::nullstr;
		if(cmd == String::nullstr) {
			errorMsg = F("missing cmd");
			return false;
		}
		String enable = params[F("enable")] | "";
		String clearOta = params[F("clearOTA")] | "";
		return dispatchSystemCommand(cmd, enable, clearOta, errorMsg);
	}
	case CommandMethodId::WebappCheck:
		if(!app.webappOta.isActive()) {
			app.webappOta.checkForUpdate(true /* ignoreEnabled: manual trigger */);
		}
		return true;
	case CommandMethodId::Unknown:
	default:
		break;
	}

	errorMsg = F("method not implemented: ");
	errorMsg.concat(methodName);
	cdebug_e(API, "Api::dispatchCommand: " ANSI_COLOR_RED "Api::dispatchCommand failed: %s" ANSI_COLOR_RESET, errorMsg.c_str());
	return false;
}

bool Api::dispatchSystemCommand(const String& cmd, const String& enable, const String& clearOta, String& errorMsg)
{
	auto parseBoolean = [](const String& value) {
		return value == F("1") || value.equalsIgnoreCase(F("true")) || value.equalsIgnoreCase(F("on")) ||
			   value.equalsIgnoreCase(F("yes"));
	};
	if(cmd.equals(F("debug"))) {
		if(enable.length() == 0) {
			errorMsg = F("missing enable");
			return false;
		}
		Serial.systemDebugOutput(parseBoolean(enable));
		return true;
	}
	if(cmd.equals(F("restart"))) {
		const String restartCommand = parseBoolean(clearOta) ? String(F("clear_ota_restart")) : String(F("restart"));
		if(!app.delayedCMD(restartCommand, 1500)) {
			errorMsg = F("system command failed");
			return false;
		}
		return true;
	}
	if(!app.delayedCMD(cmd, 1500)) {
		errorMsg = F("system command failed");
		return false;
	}
	return true;
}

bool Api::dispatchCommandFromStream(const String& method, Stream& body, String& errorMsg, bool relay,
									 int32_t lightSelector, bool rawUnionNormalized)
{
	const auto id = getCommandMethodId(method.c_str());
	const char* relayName;
	switch(id) {
	case CommandMethodId::Color:
		relayName = "color";
		break;
	case CommandMethodId::Stop:
		relayName = "stop";
		break;
	case CommandMethodId::Skip:
		relayName = "skip";
		break;
	case CommandMethodId::Pause:
		relayName = "pause";
		break;
	case CommandMethodId::Continue:
		relayName = "continue";
		break;
	case CommandMethodId::Blink:
		relayName = "blink";
		break;
	case CommandMethodId::Toggle:
		relayName = "toggle";
		break;
	case CommandMethodId::Direct:
		relayName = "direct";
		break;
	case CommandMethodId::SetOn:
	case CommandMethodId::SetOff:
	case CommandMethodId::ScanNetworks:
	case CommandMethodId::System:
	case CommandMethodId::WebappCheck:
		relayName = nullptr;
		break;
	default:
		errorMsg = F("method not implemented: ");
		errorMsg += method;
		return false;
	}
	if(id == CommandMethodId::ScanNetworks) {
		if(!app.network.isScanning()) {
			app.network.scan(false);
		}
		return true;
	}
	if(id == CommandMethodId::WebappCheck) {
		if(!app.webappOta.isActive()) {
			app.webappOta.checkForUpdate(true);
		}
		return true;
	}
	if(id == CommandMethodId::System) {
		Jsonrpc::Root root(rpcCodec().db());
		auto update = root.update();
		if(!update) {
			errorMsg = F("internal error");
			return false;
		}
		auto request = update.toSystemRequest();
		const auto status = request.importFromStream(ConfigDB::Json::format, body);
		if(!status && !(status.error == ConfigDB::Error::FormatError &&
						status.code.formatError == ConfigDB::FormatError::NotInSchema)) {
			errorMsg = F("malformed json");
			return false;
		}
		const String cmd = request.getCmd();
		if(cmd.length() == 0) {
			errorMsg = F("missing cmd");
			return false;
		}
		return dispatchSystemCommand(cmd, request.getEnable(), request.getClearOTA(), errorMsg);
	}

	// Keep the original body only when a configured MQTT master will receive it.
	String relayJson;
	MemoryDataStream buffered;
	Stream* source = &body;
	if(relay && relayName != nullptr) {
		AppConfig::Sync sync(*app.cfg);
		if(sync.getCmdMasterEnabled()) {
			relayJson = body.readString(4096);
			buffered.write(reinterpret_cast<const uint8_t*>(relayJson.c_str()), relayJson.length());
			source = &buffered;
		}
	}
	String requestJson;
	if(!rawUnionNormalized) {
		requestJson = source->readString(4096);
		if(requestJson.length() == 0 || !normalizeRawUnion(requestJson, false, errorMsg)) {
			if(errorMsg.length() == 0) {
				errorMsg = F("malformed json");
			}
			return false;
		}
		if(relayJson.length() > 0) {
			relayJson = requestJson;
		}
	}
	MemoryDataStream requestBody{std::move(requestJson)};
	if(!rawUnionNormalized) {
		source = &requestBody;
	}

	auto& jp = app.jsonproc;
	JsonProcessor::RequestParameters params;
	if(id == CommandMethodId::Blink) {
		params.ramp.value = 500;
	}
	std::vector<JsonProcessor::RequestParameters> batch;
	if(!jp.parseRequest(*source, params, (id == CommandMethodId::Color) ? &batch : nullptr, errorMsg)) {
		return false;
	}
	if(lightSelector >= 0) {
		if(params.light >= 0 && params.light != lightSelector) {
			errorMsg = F("HTTP light selector conflicts with JSON light");
			return false;
		}
		params.light = lightSelector;
		for(auto& command : batch) {
			if(command.light >= 0 && command.light != lightSelector) {
				errorMsg = F("HTTP light selector conflicts with JSON light");
				return false;
			}
			command.light = lightSelector;
		}
	}

	bool ok = true;
	switch(id) {
	case CommandMethodId::Color:
		ok = jp.runColor(params, batch, errorMsg);
		break;
	case CommandMethodId::Stop:
		ok = jp.runStop(params, errorMsg);
		break;
	case CommandMethodId::Skip:
		ok = jp.runSkip(params, errorMsg);
		break;
	case CommandMethodId::Pause:
		ok = jp.runPause(params, errorMsg);
		break;
	case CommandMethodId::Continue:
		ok = jp.runContinue(params, errorMsg);
		break;
	case CommandMethodId::Blink:
		ok = jp.runBlink(params, errorMsg);
		break;
	case CommandMethodId::Toggle:
		ok = jp.runToggle(params, errorMsg);
		break;
	case CommandMethodId::Direct:
		ok = jp.runDirect(params, errorMsg);
		break;
	case CommandMethodId::SetOn:
		ok = jp.runSetOn(params, errorMsg);
		break;
	case CommandMethodId::SetOff:
		ok = jp.runSetOff(params, errorMsg);
		break;
	default:
		break;
	}

	if(relayJson.length() > 0) {
		Jsonrpc::Root relayRoot(rpcCodec().db());
		if(auto relayUpdate = relayRoot.update()) {
			auto request = relayUpdate.toWsRequest();
			request.setJsonrpc(F("2.0"));
			request.setMethod(relayName);
			MemoryDataStream relayInput{std::move(relayJson)};
			const auto relayStatus = request.params.importFromStream(ConfigDB::Json::format, relayInput);
			if(relayStatus || (relayStatus.error == ConfigDB::Error::FormatError &&
							   relayStatus.code.formatError == ConfigDB::FormatError::NotInSchema)) {
				if(params.light >= 0) {
					request.params.setLight(params.light);
				}
				if(id == CommandMethodId::Stop || id == CommandMethodId::Skip || id == CommandMethodId::Pause) {
					auto selected = [&params](CtrlChannel channel) {
						return params.channels.count() == 0 || params.channels.contains(channel);
					};
					String lightError;
					RGBWWLed* selectedLight = app.getLight(params.light, lightError);
					if(selectedLight == nullptr) {
						return false;
					}
					if(selectedLight->getMode() == RGBWWLed::ColorMode::Hsv) {
						const HSVCT& color = selectedLight->getCurrentColor();
						if(selected(CtrlChannel::Hue)) request.params.hsv.setH(String((float(color.h) / float(RGBWW_CALC_HUEWHEELMAX)) * 360.0f, 2));
						if(selected(CtrlChannel::Sat)) request.params.hsv.setS(String((float(color.s) / float(RGBWW_CALC_MAXVAL)) * 100.0f, 2));
						if(selected(CtrlChannel::Val)) request.params.hsv.setV(String((float(color.v) / float(RGBWW_CALC_MAXVAL)) * 100.0f, 2));
						if(selected(CtrlChannel::ColorTemp)) request.params.hsv.setCt(String(color.ct));
					} else {
						const ChannelOutput& color = selectedLight->getCurrentOutput();
						if(selectedLight->usesNamedRawChannels()) {
							auto raw = request.params.raw.toRawInputNamed();
							if(selected(CtrlChannel::Red)) raw.setR(String(color.r));
							if(selected(CtrlChannel::Green)) raw.setG(String(color.g));
							if(selected(CtrlChannel::Blue)) raw.setB(String(color.b));
							if(selected(CtrlChannel::WarmWhite)) raw.setWw(String(color.ww));
							if(selected(CtrlChannel::ColdWhite)) raw.setCw(String(color.cw));
						} else {
							auto raw = request.params.raw.toRawInputIndexed();
							RGBWWLed::ChannelList rawChannels;
							selectedLight->getChannels(rawChannels);
							for(auto channel : rawChannels) {
								String value;
								if(selected(channel)) {
									switch(channel) {
									case CtrlChannel::Red: value = String(color.r); break;
									case CtrlChannel::Green: value = String(color.g); break;
									case CtrlChannel::Blue: value = String(color.b); break;
									case CtrlChannel::WarmWhite: value = String(color.ww); break;
									case CtrlChannel::ColdWhite: value = String(color.cw); break;
									default: break;
									}
								}
								raw.addItem(value);
							}
						}
					}
				}
				String rpcMessage;
				auto& codec = rpcCodec();
				if(codec.render({0, JsonRPC::Message::Kind::notification, relayName}, request.params, rpcMessage) &&
				   normalizeRawUnionForWire(rpcMessage)) {
					app.onCommandRelay(relayName, rpcMessage);
				}
			}
		}
	}

	return ok;
}



bool Api::dispatchJsonRpc(const String& json, String& errorMsg, bool relay)
{
	if(json.length() > 512) {
		errorMsg = F("message too large for parse buffer");
		return false;
	}
	BufferInputStream input(json);
	String method;
	String params;
	String authHash;
	int requestId = 0;
	bool sparse = true;
	bool paramsEmpty = false;
	if(!parseJsonRpcRequest(input, method, params, requestId, authHash, sparse, paramsEmpty, errorMsg)) {
		return false;
	}
	if(method.length() == 0) {
		errorMsg = F("missing method");
		return false;
	}
	MemoryDataStream paramsStream(std::move(params));
	return dispatchCommandFromStream(method, paramsStream, errorMsg, relay, -1, true);
}

#if defined(ARCH_HOST) && !defined(SMING_RELEASE)
bool Api::handleHostHeapTest(const HeapTestRequest& request, char* result, size_t resultSize)
{
	if(result == nullptr || resultSize == 0) {
		return false;
	}

	const char* cmd = request.cmd.c_str();
	if(std::strcmp(cmd, "get-free") == 0) {
		size_t activeBlocks = 0;
		for(const auto& allocation : heapTestAllocations) {
			activeBlocks += allocation.address != nullptr;
		}
		return std::snprintf(result, resultSize,
							 "{\"success\":true,\"free\":%u,\"current\":%u,\"limit\":%u,\"blocks\":%u}",
							 static_cast<unsigned>(system_get_free_heap_size()),
							 static_cast<unsigned>(MallocCount::getCurrent()),
							 static_cast<unsigned>(MallocCount::getAllocLimit()),
							 static_cast<unsigned>(activeBlocks)) > 0;
	}

	if(std::strcmp(cmd, "alloc") == 0) {
		const auto requestedSize = request.size;
		if(requestedSize == 0 || requestedSize > HEAP_TEST_MAX_ALLOCATION) {
			return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"size must be 1..%u\"}",
							 static_cast<unsigned>(HEAP_TEST_MAX_ALLOCATION)) > 0;
		}

		auto slot = std::find_if(heapTestAllocations.begin(), heapTestAllocations.end(),
								 [](const HeapTestAllocation& allocation) { return allocation.address == nullptr; });
		if(slot == heapTestAllocations.end()) {
			return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"allocation table full\"}") > 0;
		}
		if(!app.checkHeap(static_cast<uint32_t>(requestedSize) + 512)) {
			return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"heap floor reached\",\"free\":%u}",
							 static_cast<unsigned>(system_get_free_heap_size())) > 0;
		}

		void* address = std::malloc(static_cast<size_t>(requestedSize));
		if(address == nullptr) {
			return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"allocation failed\",\"free\":%u}",
							 static_cast<unsigned>(system_get_free_heap_size())) > 0;
		}
		std::memset(address, 0xa5, static_cast<size_t>(requestedSize));
		*slot = {address, static_cast<size_t>(requestedSize)};
		return std::snprintf(result, resultSize, "{\"success\":true,\"address\":%llu,\"size\":%u}",
						 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)),
						 static_cast<unsigned>(requestedSize)) > 0;
	}

	if(std::strcmp(cmd, "free") == 0) {
		const auto address = static_cast<uintptr_t>(request.address);
		auto allocation = std::find_if(heapTestAllocations.begin(), heapTestAllocations.end(),
									   [&](const HeapTestAllocation& entry) {
										   return reinterpret_cast<uintptr_t>(entry.address) == address && entry.address != nullptr;
									   });
		if(allocation == heapTestAllocations.end()) {
			return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"address is not an active test allocation\"}") > 0;
		}
		std::free(allocation->address);
		*allocation = {};
		return std::snprintf(result, resultSize, "{\"success\":true,\"free\":%u}",
						 static_cast<unsigned>(system_get_free_heap_size())) > 0;
	}

	return std::snprintf(result, resultSize, "{\"success\":false,\"error\":\"cmd must be alloc, free, or get-free\"}") > 0;
}
#endif

bool Api::parseJsonRpcRequest(Stream& input, String& method, String& params, int& requestId, String& authHash,
									 bool& sparse, bool& paramsEmpty, String& errorMsg, HeapTestRequest* heapTest,
									 String* notificationChannel, int32_t* lightSelector, String* extensionId,
									 bool* hasRequestId)
{
	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	auto update = root.update();
	if(!update) {
		errorMsg = F("internal error");
		return false;
	}
	auto request = update.toWsRequest();
	String rpcJson = input.readString(4096);
	if(rpcJson.length() == 0 || !normalizeRawUnion(rpcJson, true, errorMsg)) {
		if(errorMsg.length() == 0) {
			errorMsg = F("malformed json");
		}
		return false;
	}
	MemoryDataStream normalizedRequest{std::move(rpcJson)};
	const ConfigDB::Status status = request.importFromStream(ConfigDB::Json::format, normalizedRequest);
	if(!status && !(status.error == ConfigDB::Error::FormatError &&
					status.code.formatError == ConfigDB::FormatError::NotInSchema)) {
		errorMsg = F("malformed json");
		return false;
	}
	if(!status) {
		cdebug_w(API, "Api::parseJsonRpcRequest: " ANSI_COLOR_YELLOW "ignoring unknown request fields" ANSI_COLOR_RESET);
	}
	method = request.getMethod();
	requestId = request.getId().toInt();
	if(hasRequestId != nullptr) {
		*hasRequestId = request.getId().length() != 0;
	}
	authHash = request.params.getHash();
	const String sparseValue = request.params.getSparse();
	sparse = sparseValue.length() == 0 ||
		!(sparseValue == F("0") || sparseValue == F("false") || sparseValue == F("off"));
	auto fields = request.params;
#if HAS_AS7341_EXTENSION
	if(extensionId != nullptr) {
		*extensionId = fields.getExtensionId();
	}
#else
	(void)extensionId;
#endif
	if(lightSelector != nullptr) {
		*lightSelector = fields.getLight();
	}
	if(notificationChannel != nullptr) {
		*notificationChannel = fields.getChannel();
	}
	if(heapTest != nullptr && method == F("heap_test")) {
		heapTest->cmd = fields.getCmd();
		heapTest->size = fields.getSize();
		heapTest->address = fields.getAddress();
		paramsEmpty = heapTest->cmd.length() == 0 && heapTest->size == 0 && heapTest->address == 0;
		params = "";
		return true;
	}
	bool rawEmpty = true;
	using RawTag = decltype(fields.raw.getTag());
	if(fields.raw.getTag() == RawTag::Indexed) {
		auto rawValues = fields.raw.asRawInputIndexed();
		for(unsigned index = 0; index < rawValues.getItemCount(); ++index) {
			if(rawValues.getItem(index).length() > 0) {
				rawEmpty = false;
				break;
			}
		}
	} else {
		auto raw = fields.raw.asRawInputNamed();
		auto from = raw.from;
		rawEmpty = raw.getR().length() == 0 && raw.getG().length() == 0 && raw.getB().length() == 0 &&
			   raw.getWw().length() == 0 && raw.getCw().length() == 0 && from.getR().length() == 0 &&
			   from.getG().length() == 0 && from.getB().length() == 0 && from.getWw().length() == 0 &&
			   from.getCw().length() == 0;
	}
	paramsEmpty = fields.getCmd().length() == 0 && fields.getT() == 0 && fields.getS() == 0 && !fields.getR() &&
			   fields.getD() == 1 && fields.getName().length() == 0 && fields.getQ().length() == 0 &&
			   fields.getHash().length() == 0 && fields.getChannel().length() == 0 && sparseValue.length() == 0 && !fields.getAll() && !fields.getDebug() &&
			   fields.channels.getItemCount() == 0 && fields.cmds.getItemCount() == 0 && rawEmpty &&
			   fields.hsv.getH().length() == 0 && fields.hsv.getS().length() == 0 && fields.hsv.getV().length() == 0 &&
			   fields.hsv.getCt().length() == 0 && fields.hsv.from.getH().length() == 0 &&
			   fields.hsv.from.getS().length() == 0 && fields.hsv.from.getV().length() == 0 &&
			   fields.hsv.from.getCt().length() == 0;

	MemoryDataStream paramsStream;
	ConfigDB::ExportOptions options;
	options.asObject = false;
	if(ConfigDB::Json::format.exportToStream(request.params, paramsStream, options) == 0 ||
	   !paramsStream.moveString(params)) {
		errorMsg = F("malformed json");
		return false;
	}
	return true;
}

bool Api::renderData(const String& method, const JsonObject& params, String& out)
{
	return renderData(method, params, out, -1);
}

bool Api::renderData(const String& method, const JsonObject& params, String& out, int requestId)
{
	JsonVariantConst sparseParam = params[F("sparse")];
	if(sparseParam.isNull()) {
		sparseParam = params[F("S")];
	}
	const bool sparse = sparseParam.isNull() ? true :
		(sparseParam.is<bool>() ? sparseParam.as<bool>() :
		 !(sparseParam.as<String>() == F("0") || sparseParam.as<String>() == F("false") || sparseParam.as<String>() == F("off")));
	return renderData(method, sparse, out, requestId);
}

bool Api::renderData(const String& method, bool sparse, String& out, int requestId, int32_t lightSelector,
					 String* errorMsg)
{
	return renderDataImpl(method, sparse, &out, nullptr, requestId, lightSelector, errorMsg);
}

std::unique_ptr<IDataSourceStream> Api::renderDataStream(const String& method, bool sparse, int requestId,
														 int32_t lightSelector, String* errorMsg)
{
	if(requestId < 0) {
		return nullptr;
	}
	std::unique_ptr<IDataSourceStream> stream;
	if(!renderDataImpl(method, sparse, nullptr, &stream, requestId, lightSelector, errorMsg)) {
		return nullptr;
	}
	return stream;
}

bool Api::renderDataImpl(const String& method, bool sparse, String* out,
							 std::unique_ptr<IDataSourceStream>* streamOut, int requestId, int32_t lightSelector,
							 String* errorMsg)
{
	if(errorMsg != nullptr) {
		*errorMsg = String::nullstr;
	}
	auto& codec = rpcCodec();
	auto emit = [&](const JsonRPC::Message& message, const ConfigDB::Object& body) {
		if(streamOut != nullptr) {
			*streamOut = codec.renderStream(message, body);
			return static_cast<bool>(*streamOut);
		}
		return out != nullptr && codec.render(message, body, *out);
	};
	Jsonrpc::Root root(codec.db());
	const auto dataMethodId = getDataMethodId(method.c_str());

	if(dataMethodId == DataMethodId::Info) {
		if(auto update = root.update()) {
			auto info = update.toInfo();
		auto fillCommon = [&](auto& value) {
					#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
			value.device.setDeviceid(system_get_chip_id());
			#else
			value.device.setDeviceid(0);
			#endif
			value.device.setSoc(SOC);
			#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
			value.device.setCurrentRom(String(app.ota.getRomPartition().name()));
			#endif
			value.app.setGitVersion(fw_git_version);
			value.app.setBuildType(BUILD_TYPE);
			value.app.setGitDate(fw_git_date);
			AppConfig::Webapp webappCfg(*app.cfg);
			String installedVer = webappCfg.getInstalledVersion();
			value.app.setWebappVersion(installedVer.length() > 0 ? installedVer : String("unknown"));
			value.sming.setVersion(SMING_VERSION);
			IFS::FileSystem::Info fsInfo;
			if(fileGetSystemInfo(fsInfo) == FS_OK) {
				value.filesystem.setTotalBytes(fsInfo.volumeSize);
				value.filesystem.setFreeBytes(fsInfo.freeSpace);
				value.filesystem.setUsedBytes(fsInfo.volumeSize - fsInfo.freeSpace);
			}
			value.rgbww.setVersion(RGBWW_VERSION);
			value.rgbww.setQueuesize(RGBWW_ANIMATIONQSIZE);
			value.rgbww.setPresetLightFavorites(true);
			// RAW API capability: raw_bits/raw_max describe the accepted RAW
			// value range (including hardware dither bits on ESP32);
			// pwm_resolution_bits is the LEDC integer duty resolution.
			value.rgbww.setRawBits(RGBWWRawRange::bitWidth());
			value.rgbww.setRawMax(RGBWWRawRange::maxValue());
#ifdef ARCH_ESP32
			{
				AppConfig::Hardware hardwareCfg(*app.cfg);
				value.rgbww.setPwmResolutionBits(hardwareCfg.pwm.timer.getResolution());
			}
#else
			value.rgbww.setPwmResolutionBits(RGBWW_CALC_DEPTH);
#endif
			value.connection.setConnected(WifiStation.isConnected());
			if(WifiStation.isConnected()) {
				value.connection.setSsid(WifiStation.getSSID());
				value.connection.setDhcp(WifiStation.isEnabledDHCP());
				value.connection.setIp(WifiStation.getIP().toString());
				value.connection.setNetmask(WifiStation.getNetworkMask().toString());
				value.connection.setGateway(WifiStation.getNetworkGateway().toString());
				value.connection.setMac(WifiStation.getMAC());
				value.connection.setRssi(WifiStation.getRssi());
			}
			AppConfig::Network network(*app.cfg);
			const bool mqttEnabled = !app.ota.isProccessing() && network.mqtt.getEnabled();
			value.mqtt.setEnabled(mqttEnabled);
			value.mqtt.setBroker(mqttEnabled ? network.mqtt.getServer() : String::nullstr);
			value.mqtt.setTopic(mqttEnabled ? network.mqtt.getTopicBase() : String::nullstr);
			value.mqtt.setStatus(app.ota.isProccessing() ? F("ota in progress") :
				(mqttEnabled ? (app.mqttclient.isRunning() ? F("running") : F("configured but not running")) : F("disabled")));
			value.homeassistant.setEnabled(mqttEnabled && network.mqtt.homeassistant.getEnable());
			value.homeassistant.setDiscoveryPrefix(mqttEnabled ? network.mqtt.homeassistant.getDiscoveryPrefix() : String::nullstr);
			value.homeassistant.setNodeID(mqttEnabled ? network.mqtt.homeassistant.getNodeId() : String::nullstr);
			if(app.ota.isProccessing()) {
				value.ota.setStatus(F("in progress"));
			}
		};
			if(!sparse) {
				auto full = info.toInfoFullParams();
				full.setVersion(2);
				fillCommon(full);
				auto& runtime = full.runtime;
				runtime.setUptime(app.getUptime());
				runtime.setHeapFree(app.getFreeHeapSize());
				runtime.setMinfreeHeapRuntime(app.getMinimumHeapUptime());
				runtime.setMinfreeHeap10min(app.getMinimumHeap10min());
				runtime.setHeapLowErrUptime(app.getHeapLowErrUptime());
				runtime.setHeapLowErr10min(app.getHeapLowErr10min());
				auto& debug = full.debug;
				debug.setHttpActiveConnections(app.webserver.getHttpActiveConnections());
				debug.setWebsocketConnections(app.webserver.getWebsocketConnectionCount());
				debug.setEventserverClients(app.eventserver.activeClients);
				if(app.controllers) {
					debug.setMdnsHostnameChanges(app.controllers->hostnameChanges);
					debug.setMdnsIpChanges(app.controllers->ipChanges);
				}
			}
			else {
				auto stat = info.toInfoStaticParams();
				stat.setVersion(2);
				fillCommon(stat);
			}
		}
		const auto infoBody = root.asInfo();
		if(!sparse) {
			if(requestId >= 0) {
				return emit({requestId, JsonRPC::Message::Kind::result, method}, infoBody.asInfoFullParams());
			}
			return out != nullptr && codec.renderPayload(infoBody.asInfoFullParams(), *out);
		}
		if(requestId >= 0) {
			return emit({requestId, JsonRPC::Message::Kind::result, method}, infoBody.asInfoStaticParams());
		}
		return out != nullptr && codec.renderPayload(infoBody.asInfoStaticParams(), *out);
	}

	if(dataMethodId == DataMethodId::Color) {
		String lightError;
		RGBWWLed* selectedLight = app.getLight(lightSelector, lightError);
		if(selectedLight == nullptr) {
			if(errorMsg != nullptr) {
				*errorMsg = lightError;
			}
			return false;
		}
		if(auto update = root.update()) {
			auto color = update.toColor();
			if(selectedLight->getMode() == RGBWWLed::ColorMode::Raw) {
				ChannelOutput output = selectedLight->getCurrentOutput();
				auto raw = color.toRaw();
				if(selectedLight->usesNamedRawChannels()) {
					auto named = raw.toRawNamed();
					named.setR(output.r);
					named.setG(output.g);
					named.setB(output.b);
					named.setWw(output.ww);
					named.setCw(output.cw);
				} else {
					auto indexed = raw.toRawIndexed();
					RGBWWLed::ChannelList channels;
					selectedLight->getChannels(channels);
					for(auto channel : channels) {
						switch(channel) {
						case CtrlChannel::Red: indexed.addItem(output.r); break;
						case CtrlChannel::Green: indexed.addItem(output.g); break;
						case CtrlChannel::Blue: indexed.addItem(output.b); break;
						case CtrlChannel::WarmWhite: indexed.addItem(output.ww); break;
						case CtrlChannel::ColdWhite: indexed.addItem(output.cw); break;
						default: indexed.addItem(0); break;
						}
					}
				}
			} else {
				float h, s, v;
				int ct;
				HSVCT current = selectedLight->getCurrentColor();
				current.asRadian(h, s, v, ct);
				auto hsv = color.toHsv();
				hsv.setH(h);
				hsv.setS(s);
				hsv.setV(v);
				hsv.setCt(ct);
			}
		}
		if(requestId >= 0) {
			if(out == nullptr) {
				return emit({requestId, JsonRPC::Message::Kind::result, method}, root.asColor());
			}
			const bool rendered = codec.render({requestId, JsonRPC::Message::Kind::result, method}, root.asColor(), *out) &&
				normalizeRawUnionForWire(*out);
			if(!rendered && errorMsg != nullptr) {
				*errorMsg = F("Failed to render color response");
			}
			return rendered;
		}
		const bool rendered = out != nullptr && codec.renderPayload(root.asColor(), *out) && normalizeRawUnionForWire(*out);
		if(!rendered && errorMsg != nullptr) {
			*errorMsg = F("Failed to render color response");
		}
		return rendered;
	}

	if(dataMethodId == DataMethodId::Networks) {
		if(auto update = root.update()) {
			auto networks = update.toNetworks().toNetworksParams();
			const bool scanning = app.network.isScanning();
			networks.setScanning(scanning);
			if(!scanning) {
				BssList available = app.network.getAvailableNetworks();
				for(unsigned int i = 0; i < available.count(); ++i) {
					if(available[i].hidden || !isPrintableSsid(available[i].ssid)) {
						continue;
					}
					auto item = networks.available.addItem();
					item.setId(String(available[i].getHashId()));
					item.setSsid(available[i].ssid);
					item.setSignal(available[i].rssi);
					item.setEncryption(available[i].getAuthorizationMethodName());
					if(i >= 25) {
						break;
					}
				}
			}
		}
		if(requestId >= 0) {
			return emit({requestId, JsonRPC::Message::Kind::result, method}, root.asNetworks().asNetworksParams());
		}
		return out != nullptr && codec.renderPayload(root.asNetworks().asNetworksParams(), *out);
	}

	return false;
}



bool Api::handleHosts(const JsonObject& params, std::unique_ptr<IDataSourceStream>& out, String& errorMsg)
{
	if(!app.controllers) {
		errorMsg = F("Controllers not initialized");
		return false;
	}

	const bool showAll = (params[F("all")] == "1") || (params[F("all")] == "true");
	const bool showDebug = (params[F("debug")] == "1") || (params[F("debug")] == "true");

	Controllers::JsonFilter filter = (showAll || showDebug) ? Controllers::ALL_ENTRIES : Controllers::VISIBLE_ONLY;

	out = app.controllers->createJsonStream(filter, false);
	if(!out) {
		errorMsg = F("could not create hosts stream");
		return false;
	}

	return true;
}

bool Api::handleConfig(const JsonObject& params, std::unique_ptr<IDataSourceStream>& out, String& errorMsg)
{
	(void)params;

	if(!app.cfg) {
		errorMsg = F("ConfigDB not initialized");
		return false;
	}

	out = app.cfg->createExportStream(ConfigDB::Json::format);
	if(!out) {
		errorMsg = F("could not create config response");
		return false;
	}

	return true;
}
