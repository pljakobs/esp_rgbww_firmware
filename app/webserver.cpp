#include <ArduinoJson.h>
#include <IFS/FileSystem.h>
#include <Data/Stream/MemoryDataStream.h>

/**
 * @file
 * @author  Patrick Jahns http://github.com/patrickjahns
 * 			Peter Jakobs http://github.com/pljakobs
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
 */

#include <RGBWWCtrl.h>
#include <BufferInputStream.h>
#include <apihandler.h>
#include <Data/WebHelpers/base64.h>
#include <Crypto/Sha2.h>
#include <cstring>
#include <array>
#include <memory>
#include <stdio.h>

#include <Network/Http/Websocket/WebsocketResource.h>
#include <Storage.h>
#include <config.h>
#include <configbackup.h>
#if defined(ARCH_ESP8266) || defined(ARCH_ESP32)
extern "C" {
#include <lwip/tcp.h>
}
#endif

#include <fileMap.h>
#include "EventQueueMonitor.h"
#include <FadeTiming.h>

IMPORT_FSTR_LOCAL(api_docs, PROJECT_DIR "/api-docs.html");
IMPORT_FSTR_LOCAL(api_openapi, PROJECT_DIR "/openapi.generated.json.gz");

//#define NOCACHE

namespace {
constexpr size_t INFO_DOC_CAPACITY_V1 = 768;
constexpr size_t INFO_DOC_CAPACITY_V2 = 1536;
constexpr size_t WS_INFO_RESPONSE_OVERHEAD = 300;
constexpr size_t WS_INFO_RESPONSE_CAPACITY = INFO_DOC_CAPACITY_V1 + WS_INFO_RESPONSE_OVERHEAD;
constexpr size_t WS_MAX_QUEUED_OUTPUTS = 4;

struct WsQueuedOutput {
	std::unique_ptr<IDataSourceStream> stream;
	String payload;
	uint32_t timingId = 0;
};

bool parseLightSelector(const String& value, int32_t& selector, String& error)
{
	selector = -1;
	if(value.length() == 0) {
		return true;
	}
	uint32_t parsed = 0;
	for(unsigned i = 0; i < value.length(); ++i) {
		const char digit = value[i];
		if(digit < '0' || digit > '9' || parsed > (65535u - unsigned(digit - '0')) / 10u) {
			error = F("light selector must be an index from 0 to 65535");
			return false;
		}
		parsed = parsed * 10u + unsigned(digit - '0');
	}
	selector = static_cast<int32_t>(parsed);
	return true;
}

bool appendEventQueueHealth(String& payload)
{
	if(payload.length() < 2 || payload[payload.length() - 1] != '}') {
		cdebug_e(APPLICATIONWEBSERVER, "onInfo: rendered response is not a JSON object");
		return false;
	}

	const auto health = EventQueueMonitor::snapshot();
	char json[256];
	int length;
	if(!health.available) {
		// Monitor compiled out or failed to start: report availability only,
		// omitting the meaningless all-zero statistics.
		length = snprintf(json, sizeof(json), ",\"event_queue\":{\"available\":false}");
	} else {
		length = snprintf(
			json, sizeof(json),
			",\"event_queue\":{\"available\":true,\"stalled\":%s,\"pending\":%s,"
			"\"has_dispatched\":%s,\"probes\":%lu,\"dispatched\":%lu,"
			"\"enqueue_failures\":%lu,\"consecutive_failures\":%lu,\"stalls\":%lu,"
			"\"last_dispatch_ms_ago\":%lu,\"pending_ms\":%lu}",
			health.stalled ? "true" : "false",
			health.pending ? "true" : "false", health.hasDispatched ? "true" : "false",
			static_cast<unsigned long>(health.probes), static_cast<unsigned long>(health.dispatched),
			static_cast<unsigned long>(health.enqueueFailures),
			static_cast<unsigned long>(health.consecutiveFailures), static_cast<unsigned long>(health.stalls),
			static_cast<unsigned long>(health.lastDispatchMsAgo), static_cast<unsigned long>(health.pendingMs));
	}
	if(length < 0 || static_cast<size_t>(length) >= sizeof(json)) {
		cdebug_e(APPLICATIONWEBSERVER, "onInfo: failed to format event queue health");
		return false;
	}

	payload.remove(payload.length() - 1);
	payload += json;
	payload += '}';
	return true;
}

// Per-connection WebSocket authentication state, attached via setUserData().
// Allocated in wsConnected(), released in wsDisconnected(). The challenge is a
// one-shot nonce handed to the client in an "authentication required" reply and
// consumed by the next "authenticate" message.
struct WsAuthState {
	bool authenticated = false;
	bool runtimeInfoSubscribed = false;
	bool lightsSubscribed = false;
#if HAS_INA219_EXTENSION
	bool currentSubscribed = false;
#endif
	String challenge;
	std::array<WsQueuedOutput, WS_MAX_QUEUED_OUTPUTS> pendingOutput{};
	size_t pendingHead{};
	size_t pendingCount{};
	std::shared_ptr<RpcCodec::StreamTask> activeStream;
	std::shared_ptr<uint8_t> lifetimeToken = std::make_shared<uint8_t>(0);
};

void flushWsOutput(WebsocketConnection& socket);

bool queueWsOutput(WebsocketConnection& socket, WsQueuedOutput output, bool mustKeep = true)
{
	auto* state = static_cast<WsAuthState*>(socket.getUserData());
	if(state == nullptr) {
		return output.stream ? socket.send(output.stream.release()) : socket.sendString(output.payload);
	}
	if(state->pendingCount >= WS_MAX_QUEUED_OUTPUTS) {
		if(mustKeep) {
			socket.close();
		}
		return false;
	}
	state->pendingOutput[(state->pendingHead + state->pendingCount) % WS_MAX_QUEUED_OUTPUTS] = std::move(output);
	++state->pendingCount;
	flushWsOutput(socket);
	return true;
}

void queueWsPayload(WebsocketConnection& socket, const char* payload, size_t length, bool mustKeep = false,
					uint32_t timingId = 0)
{
	if(payload == nullptr || length == 0) {
		return;
	}
	WsQueuedOutput output;
	output.timingId = timingId;
	output.payload.reserve(length);
	if(!output.payload.concat(payload, length)) {
		return;
	}
	queueWsOutput(socket, std::move(output), mustKeep);
}

void queueWsStream(WebsocketConnection& socket, std::unique_ptr<IDataSourceStream> stream)
{
	if(!stream) {
		return;
	}
	WsQueuedOutput output;
	output.stream = std::move(stream);
	queueWsOutput(socket, std::move(output));
}

void flushWsOutput(WebsocketConnection& socket)
{
	auto* state = static_cast<WsAuthState*>(socket.getUserData());
	if(state == nullptr || state->activeStream) {
		return;
	}
	std::weak_ptr<uint8_t> lifetimeToken = state->lifetimeToken;

	while(state->pendingCount != 0) {
		auto output = std::move(state->pendingOutput[state->pendingHead]);
		state->pendingOutput[state->pendingHead] = {};
		state->pendingHead = (state->pendingHead + 1) % WS_MAX_QUEUED_OUTPUTS;
		--state->pendingCount;
		if(!output.stream) {
			FADE_TIMING_ONLY(const auto timingPort = output.timingId ? socket.getConnection()->getRemotePort() : 0;
			if(output.timingId) FadeTiming::record(FadeTiming::Event::Send, output.timingId, timingPort);)
			const bool sent = socket.sendString(output.payload);
			FADE_TIMING_ONLY(if(output.timingId) FadeTiming::record(FadeTiming::Event::Sent, output.timingId, sent, timingPort);)
			if(lifetimeToken.expired() || socket.getUserData() != state) {
				return;
			}
			if(!sent) {
				socket.close();
				return;
			}
			continue;
		}

		WebsocketConnection* socketPtr = &socket;
		auto task = rpcCodec().sendWebsocketStream(socket, std::move(output.stream), [socketPtr, lifetimeToken](bool success) {
			auto lifetime = lifetimeToken.lock();
			if(!lifetime) {
				return;
			}
			auto* current = static_cast<WsAuthState*>(socketPtr->getUserData());
			if(current == nullptr) {
				return;
			}
			current->activeStream.reset();
			if(!success) {
				socketPtr->close();
				return;
			}
			flushWsOutput(*socketPtr);
		});
		if(lifetimeToken.expired() || socket.getUserData() != state) {
			return;
		}
		state->activeStream = std::move(task);
		if(!state->activeStream) {
			socket.close();
			return;
		}
		return;
	}
}

// Generate a 16-byte random nonce as a 32-char lowercase hex string.
String wsMakeChallenge()
{
	static const char hex[] = "0123456789abcdef";
	char buf[33];
	for(int i = 0; i < 16; i++) {
		uint8_t b = static_cast<uint8_t>(os_random() & 0xFF);
		buf[i * 2] = hex[b >> 4];
		buf[i * 2 + 1] = hex[b & 0x0F];
	}
	buf[32] = '\0';
	return String(buf);
}

// Shared-secret challenge-response digest used by the WebSocket auth handshake.
// Canonical input is "<challenge>:<password>" (SHA-256, lowercase hex).
// The client must compute the identical string to authenticate.
String wsComputeAuthHash(const String& challenge, const String& password)
{
	String canonical;
	canonical.reserve(challenge.length() + password.length() + 1);
	canonical += challenge;
	canonical += ':';
	canonical += password;
	Crypto::Sha256 ctx;
	ctx.update(canonical.c_str(), canonical.length());
	return Crypto::toString(ctx.getHash());
}
}

// ToDo: think about implementing a parameterized API to read objects from appData by id

ApplicationWebserver::ApplicationWebserver()
{
	_running = false;
	// keep some heap space free
	// value is a good guess and tested to not crash when issuing multiple parallel requests
	HttpServerSettings settings;
	settings.maxActiveConnections = HTTP_MAX_CONNECTIONS;
	settings.minHeapSize = MINIMUM_HEAP_ACCEPT;
	settings.keepAliveSeconds = 5; // do not close instantly when no transmission occurs. some clients are a bit slow (like FHEM)
#ifdef ARCH_ESP8266
	// Stability workaround: reduce overlap pressure without starving browser traffic.
	// Keep enough concurrent HTTP slots for page/API usage, but disable keepalive
	// reuse on ESP8266 so sockets close immediately after each response.
	settings.maxActiveConnections = WEBSERVER_MAX_CONN_DEFAULT;
	settings.keepAliveSeconds = 0;
#endif
	// Retain a copy so setMaxActiveConnections() can re-configure the limit at
	// runtime without losing the heap/keep-alive settings established here.
	_serverSettings = settings;
	configure(settings);

	// Only JSON POST endpoints need the request body buffered into a String.
	// The old wildcard parser caused heap pressure for every POST request.
	setBodyParser(MIME_JSON, bodyToStringParser);
}

void ApplicationWebserver::setMaxActiveConnections(uint16_t n)
{
	if(_serverSettings.maxActiveConnections == n) {
		return;
	}
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::setMaxActiveConnections: " ANSI_COLOR_BLUE "ApplicationWebserver::setMaxActiveConnections " ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE " -> " ANSI_COLOR_CYAN "%u" ANSI_COLOR_RESET,
			_serverSettings.maxActiveConnections, n);
	_serverSettings.maxActiveConnections = n;
	// configure() reassigns the live limit read by TcpServer::onAccept; it only
	// adds body parsers, so the JSON body parser set in the constructor is kept.
	configure(_serverSettings);
}

void ApplicationWebserver::applyOtaLoadShedding(bool otaActive)
{
#ifdef ARCH_ESP8266
	// During the OTA download the outbound HTTP client + LittleFS writes hold most
	// of the free heap. Clamp inbound connections to a single slot so a burst of
	// browser polls (/info, /webapp_status) cannot allocate the device into OOM;
	// restore the normal limit once the download completes. setMaxActiveConnections
	// no-ops when the value is unchanged, so repeated calls are cheap.
	setMaxActiveConnections(otaActive ? WEBAPP_OTA_MAX_CONN : WEBSERVER_MAX_CONN_DEFAULT);
#else
	(void)otaActive;
#endif
}


void ApplicationWebserver::init()
{
	paths.setDefault(HttpPathDelegate(&ApplicationWebserver::onFile, this));
	paths.set("/", HttpPathDelegate(&ApplicationWebserver::onIndex, this));
	paths.set(F("/webapp"), HttpPathDelegate(&ApplicationWebserver::onWebapp, this));
	paths.set(F("/config"), HttpPathDelegate(&ApplicationWebserver::onConfig, this));
	paths.set(F("/api/docs"), HttpPathDelegate(&ApplicationWebserver::onApiDocs, this));
	paths.set(F("/api/docs/"), HttpPathDelegate(&ApplicationWebserver::onApiDocs, this));
	paths.set(F("/api/openapi.json"), HttpPathDelegate(&ApplicationWebserver::onOpenApi, this));
	paths.set(F("/catalog"), HttpPathDelegate(&ApplicationWebserver::onCatalog, this));
#if FADE_TIMING_DIAGNOSTICS && defined(ARCH_ESP32)
	paths.set(F("/debug/fade-timing"), HttpPathDelegate(&ApplicationWebserver::onFadeTiming, this));
#endif
	paths.set(F("/info"), HttpPathDelegate(&ApplicationWebserver::onInfo, this));
	paths.set(F("/color"), HttpPathDelegate(&ApplicationWebserver::onColor, this));
	paths.set(F("/networks"), HttpPathDelegate(&ApplicationWebserver::onNetworks, this));
	paths.set(F("/scan_networks"), HttpPathDelegate(&ApplicationWebserver::onScanNetworks, this));
	paths.set(F("/webapp_status"), HttpPathDelegate(&ApplicationWebserver::onWebappStatus, this));
	paths.set(F("/webapp_check"), HttpPathDelegate(&ApplicationWebserver::onWebappCheck, this));
	paths.set(F("/system"), HttpPathDelegate(&ApplicationWebserver::onSystemReq, this));
	paths.set(F("/update"), HttpPathDelegate(&ApplicationWebserver::onUpdate, this));
	paths.set(F("/connect"), HttpPathDelegate(&ApplicationWebserver::onConnect, this));
	paths.set(F("/ping"), HttpPathDelegate(&ApplicationWebserver::onPing, this));
	paths.set(F("/hosts"), HttpPathDelegate(&ApplicationWebserver::onHosts, this));
	paths.set(F("/data"), HttpPathDelegate(&ApplicationWebserver::onData, this));
	paths.set(F("/config/backups"), HttpPathDelegate(&ApplicationWebserver::onConfigBackups, this));
	paths.set(F("/config/backups/restore"), HttpPathDelegate(&ApplicationWebserver::onConfigBackupRestore, this));

	// basic settings
	paths.set(F("/on"), HttpPathDelegate(&ApplicationWebserver::onSetOn, this));
	paths.set(F("/off"), HttpPathDelegate(&ApplicationWebserver::onSetOff, this));

	// animation controls
	paths.set(F("/stop"), HttpPathDelegate(&ApplicationWebserver::onStop, this));
	paths.set(F("/skip"), HttpPathDelegate(&ApplicationWebserver::onSkip, this));
	paths.set(F("/pause"), HttpPathDelegate(&ApplicationWebserver::onPause, this));
	paths.set(F("/continue"), HttpPathDelegate(&ApplicationWebserver::onContinue, this));
	paths.set(F("/blink"), HttpPathDelegate(&ApplicationWebserver::onBlink, this));
	paths.set(F("/toggle"), HttpPathDelegate(&ApplicationWebserver::onToggle, this));

	// redirectors for initial configuration
	paths.set(F("/canonical.html"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this));
	paths.set(F("/generate_204"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this)); //android
	paths.set(F("/static/hotspot.txt"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this));
	paths.set(F("/connecttest.txt"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this)); //Windows
	paths.set(F("/hotspot-detect.html"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this)); //iOS/macOS
	paths.set(F("/nmcheck.gnome.org"), HttpPathDelegate(&ApplicationWebserver::onRedirector, this)); //Linux (NetworkManager)

	// websocket api
	wsResource = new WebsocketResource();
	wsResource->setConnectionHandler([this](WebsocketConnection& socket) { this->wsConnected(socket); });
	wsResource->setMessageHandler([this](WebsocketConnection& socket, const String& message) {
		this->wsMessage(socket, message);
	});
	wsResource->setDisconnectionHandler([this](WebsocketConnection& socket) { this->wsDisconnected(socket); });
	paths.set("/ws", wsResource);

	_init = true;
}

void ApplicationWebserver::wsConnected(WebsocketConnection& socket)
{
    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsConnected: " ANSI_COLOR_BLUE "===>wsConnected" ANSI_COLOR_RESET);

    // Cap concurrent websocket clients: evict the oldest so stale browser tabs
    // cannot pin down the small TCP PCB pool and starve new connections.
    while(webSockets.size() >= WEBSERVER_MAX_WEBSOCKETS) {
        WebsocketConnection* oldest = webSockets[0];
        if(oldest == nullptr || oldest == &socket) {
            webSockets.removeElementAt(0);
            continue;
        }
        cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsConnected: " ANSI_COLOR_BLUE "websocket limit (" ANSI_COLOR_CYAN "%u" ANSI_COLOR_BLUE ") reached — evicting oldest client" ANSI_COLOR_RESET, (unsigned)WEBSERVER_MAX_WEBSOCKETS);
        oldest->close(); // triggers wsDisconnected(), which removes it from the list
        if(webSockets.size() > 0 && webSockets[0] == oldest) {
            // close() completed without the disconnect callback firing yet —
            // drop it from the list now so we never evict twice.
            webSockets.removeElementAt(0);
        }
    }

    // Prevent memory leaks if userData was previously set
    delete static_cast<WsAuthState*>(socket.getUserData());
    socket.setUserData(new WsAuthState());

    webSockets.addElement(&socket);
    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsConnected: " ANSI_COLOR_BLUE "===>nr of websockets: " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, webSockets.size());

    // Send single-allocation JSON payload directly
    if (app.webappOta.isActive()) {
        DynamicJsonDocument rpcDoc(320);
        JsonObject rpcRoot = rpcDoc.to<JsonObject>();
        rpcRoot[F("jsonrpc")] = F("2.0");
        rpcRoot[F("method")] = F("webapp_ota_status");

        JsonObject rpcParams = rpcRoot.createNestedObject(F("params"));
        app.webappOta.fillStatusJson(rpcParams);

		const String payload = Json::serialize(rpcRoot);
		queueWsPayload(socket, payload.c_str(), payload.length(), true);
    }
}

void ApplicationWebserver::wsDisconnected(WebsocketConnection& socket)
{
    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsDisconnected: " ANSI_COLOR_BLUE "<===wsDisconnected" ANSI_COLOR_RESET);

	auto* state = static_cast<WsAuthState*>(socket.getUserData());
	if(state != nullptr && state->activeStream) {
		state->activeStream->cancel();
	}
	if(state != nullptr) {
		state->lifetimeToken.reset();
	}
	delete state;
    socket.setUserData(nullptr);

    webSockets.removeElement(&socket);
    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsDisconnected: " ANSI_COLOR_BLUE "===>nr of websockets: " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, webSockets.size());
}

#if HAS_AS7341_EXTENSION
static const char* fdCaptureStateName(As7341FdCapture::State state);

namespace
{
// Per-capture state for the websocket sample stream. A binary frame carries
// raw little-endian uint16 samples in capture order, so neither a retention
// buffer nor JSON serialisation is needed on the device.
struct FdWsStreamState {
	WebsocketConnection* socket = nullptr;
	std::weak_ptr<uint8_t> lifetime;
	uint32_t streamed = 0;
};

void sendFdWsResult(WebsocketConnection& socket, const As7341FdCapture::Result& capture, uint32_t streamed)
{
	StaticJsonDocument<640> doc;
	doc["jsonrpc"] = "2.0";
	doc["method"] = "extensions.flicker_result";
	JsonObject params = doc.createNestedObject("params");
	params["extension_id"] = As7341Extension::id;
	params["state"] = fdCaptureStateName(capture.state);
	params["error"] = capture.error;
	params["sample_count"] = capture.sampleCount;
	params["streamed_count"] = streamed;
	params["duration_ms"] = capture.settings.durationMs;
	params["gain"] = capture.settings.gain;
	params["fd_time"] = capture.settings.fdTime;
	params["sample_period_us"] = capture.samplePeriodUs;
	if(capture.samplePeriodUs > 0) {
		params["sample_rate_hz"] = 1000000.0 / capture.samplePeriodUs;
	}
	JsonObject stats = params.createNestedObject("stats");
	stats["min"] = capture.stats.minValue;
	stats["max"] = capture.stats.maxValue;
	stats["mean"] = capture.stats.mean;
	stats["stddev"] = capture.stats.stddev;
	stats["flash_count"] = capture.stats.flashCount;
	stats["saturated"] = capture.stats.saturated;
	stats["fifo_overflow"] = capture.stats.fifoOverflow;
	if(capture.debug.valid) {
		JsonObject debug = params.createNestedObject("debug");
		debug["enable"] = capture.debug.enable;
		debug["fd_status"] = capture.debug.fdStatus;
		debug["fifo_level"] = capture.debug.fifoLevel;
	}
	String payload;
	serializeJson(doc, payload);
	queueWsPayload(socket, payload.c_str(), payload.length(), true);
}
} // namespace
#endif

void ApplicationWebserver::wsMessage(WebsocketConnection& socket, const String& message)
{
    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsMessage: " ANSI_COLOR_BLUE "" ANSI_COLOR_GREEN " %s" ANSI_COLOR_RESET, message.c_str());

	BufferInputStream requestStream(message);
	String methodName;
	String paramsJson;
	String authHash;
	String notificationChannel;
	String extensionId;
	bool hasRequestId = false;
	int requestId = 0;
	int32_t lightSelector = -1;
	bool sparse = true;
	bool paramsEmpty = true;
	String errorMsg;
	int errorCode = 0;
	bool dataIsColor = false;
	Api::HeapTestRequest* heapTestRequest = nullptr;
#if defined(ARCH_HOST) && !defined(SMING_RELEASE)
	Api::HeapTestRequest heapTest;
	heapTestRequest = &heapTest;
#endif

	if(!app.api || !app.api->parseJsonRpcRequest(requestStream, methodName, paramsJson, requestId, authHash, sparse, paramsEmpty, errorMsg, heapTestRequest, &notificationChannel, &lightSelector, &extensionId, &hasRequestId)) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto error = update.toRpcError();
			error.setCode(-32700);
			error.setMessage(F("Parse error"));
		}
		if(auto parseErrorStream = codec.renderStream({0, JsonRPC::Message::Kind::error, ""}, root.asRpcError())) {
			queueWsStream(socket, std::move(parseErrorStream));
		}
        return;
    }

	const char* method = methodName.c_str();

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsMessage: " ANSI_COLOR_BLUE "Websocket message: method= " ANSI_COLOR_GREEN "%s" ANSI_COLOR_RESET, method);

	// Determine target buffer capacity based on the specific method requested
	size_t responseCapacity = 512; // Default for simple getters/commands
	const bool isInfoMethod = (strcmp_P(method, PSTR("info")) == 0) || (strcmp_P(method, PSTR("getInfo")) == 0);
	if(isInfoMethod) {
		responseCapacity = WS_INFO_RESPONSE_CAPACITY;
	}
	const uint32_t infoHeapSnapshot = app.getFreeHeapSize();

	// ---- Phase 1: decide the outcome without emitting any JSON ----------
	// Streamed bytes can't be un-written, so all auth/method decisions (and any
	// command side effects) happen here; phase 2 then streams the envelope once.
	enum ResultKind { RK_None, RK_Authenticated, RK_SubTrue, RK_SubFalse, RK_CommandSuccess, RK_Data, RK_SpectrumStarted };
	ResultKind resultKind = RK_None;
	bool dataIsInfo = false;
	String challenge; // non-empty => included in the JSON-RPC error object's "challenge" field

	// ---- WebSocket authentication gate ----------------------------------
	// When the API is secured, a connection must complete the challenge-
	// response handshake before any state-changing method is accepted. Only the
	// "authenticate" method is allowed through; connection liveness is handled
	// below the RPC layer by PING/PONG control frames.
	ensureSecurityCache();
	const bool wsSecured = (_apiSecuredCache == 1);
	WsAuthState* wsAuth = static_cast<WsAuthState*>(socket.getUserData());
	const bool isAuthMethod = strcmp_P(method, PSTR("authenticate")) == 0;
	const bool isSubscribeMethod = std::strcmp(method, "subscribe") == 0;
	const bool isUnsubscribeMethod = std::strcmp(method, "unsubscribe") == 0;
	const bool isLegacySubscribeMethod = std::strcmp(method, "runtime_info_subscribe") == 0 ||
											 std::strcmp(method, "subscribe_runtime_info") == 0;
	const bool isLegacyUnsubscribeMethod = std::strcmp(method, "runtime_info_unsubscribe") == 0 ||
										   std::strcmp(method, "unsubscribe_runtime_info") == 0;

	if(isAuthMethod) {
		const String& clientHash = authHash;
		if(!wsSecured) {
			// Nothing to prove when security is disabled.
			if(wsAuth) {
				wsAuth->authenticated = true;
			}
			resultKind = RK_Authenticated;
		} else if(wsAuth == nullptr) {
			errorCode = -32603;
			errorMsg = F("internal error: no auth state");
		} else if(wsAuth->challenge.length() == 0) {
			// No outstanding challenge — issue one and ask the client to retry.
			wsAuth->challenge = wsMakeChallenge();
			errorCode = -32001;
			errorMsg = F("authentication required");
			challenge = wsAuth->challenge;
		} else {
			const String expected = wsComputeAuthHash(wsAuth->challenge, _apiPasswordCache);
			if(expected.length() && clientHash.equalsIgnoreCase(expected)) {
				wsAuth->authenticated = true;
				wsAuth->challenge = ""; // consume the nonce
				resultKind = RK_Authenticated;
			} else {
				// Wrong hash — hand out a fresh challenge for the next attempt.
				wsAuth->challenge = wsMakeChallenge();
				errorCode = -32001;
				errorMsg = F("authentication failed");
				challenge = wsAuth->challenge;
			}
		}
	} else if(wsSecured && (wsAuth == nullptr || !wsAuth->authenticated)) {
		// Unauthenticated request on a secured API: refuse and issue a challenge.
		challenge = wsMakeChallenge();
		if(wsAuth) {
			wsAuth->challenge = challenge;
		}
		errorCode = -32001;
		errorMsg = F("authentication required");
	} else if(method[0] == '\0') {
		errorCode = -32600;
		errorMsg = F("missing method");
#if HAS_AS7341_EXTENSION
	} else if(std::strcmp(method, "extensions.start_measurement") == 0) {
		StaticJsonDocument<512> envelope;
		const auto parseStatus = deserializeJson(envelope, message);
		const bool validId = !parseStatus && envelope[F("id")].is<int32_t>();
		const bool validExtensionId = !parseStatus && envelope[F("params")][F("extension_id")].is<const char*>();
		if(!hasRequestId || !validId || !validExtensionId || extensionId.length() == 0) {
			errorCode = -32602;
			errorMsg = F("integer request id and string extension_id are required");
		} else if(extensionId != As7341Extension::id || !app.as7341 || !app.as7341->available()) {
			errorCode = -32004;
			errorMsg = F("extension unavailable");
		} else if(app.as7341->busy()) {
			errorCode = -32010;
			errorMsg = F("measurement busy");
		} else if(!wsAuth) {
			errorCode = -32603;
			errorMsg = F("internal error: no connection state");
		} else {
			std::weak_ptr<uint8_t> lifetime = wsAuth->lifetimeToken;
			auto* requester = &socket;
			if(app.as7341->start([this, requester, lifetime]() {
				if(lifetime.expired()) return;
				String payload;
				if(renderAs7341(payload, true)) {
					queueWsPayload(*requester, payload.c_str(), payload.length(), true);
				} else {
					cdebug_e(APPLICATIONWEBSERVER, "AS7341: unable to render completion notification");
					requester->close();
				}
			})) {
				resultKind = RK_SpectrumStarted;
			} else {
				errorCode = -32603;
				errorMsg = F("measurement could not be started");
			}
		}
	} else if(std::strcmp(method, "extensions.flicker_capture") == 0) {
		// Streaming FD capture: the start result is sent immediately, then raw
		// samples arrive as binary frames while the capture runs, followed by an
		// "extensions.flicker_result" notification with stats/errors. No 16 KB
		// retention buffer is allocated on the device.
		// The generic JSON-RPC parameter schema does not know the capture
		// settings, so read them from the raw request envelope (paramsJson has
		// already been filtered through that schema).
		As7341FdCapture::Settings settings{};
		bool settingsValid = true;
		StaticJsonDocument<512> doc;
		if(!deserializeJson(doc, message)) {
			JsonVariant params = doc[F("params")];
			if(!params.isNull() && !params.is<JsonObject>()) {
				settingsValid = false;
			} else if(params.is<JsonObject>()) {
				for(JsonPair entry : params.as<JsonObject>()) {
					const char* key = entry.key().c_str();
					JsonVariant value = entry.value();
					if(strcmp(key, "duration_ms") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
						settings.durationMs = value.as<unsigned>();
					else if(strcmp(key, "gain") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 10)
						settings.gain = value.as<unsigned>();
					else if(strcmp(key, "fd_time") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
						settings.fdTime = value.as<unsigned>();
					else if(strcmp(key, "flash_sigma") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 255)
						settings.flashSigma = value.as<unsigned>();
					else if(strcmp(key, "flash_min_delta") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
						settings.flashMinDelta = value.as<unsigned>();
					else
						settingsValid = false;
				}
			}
		}
		if(!hasRequestId) {
			errorCode = -32602;
			errorMsg = F("an integer request id is required");
		} else if(!settingsValid || !As7341FdCapture::validate(settings)) {
			errorCode = -32602;
			errorMsg = F("invalid capture settings");
		} else if(!app.as7341 || !app.as7341->available()) {
			errorCode = -32004;
			errorMsg = F("extension unavailable");
		} else if(app.as7341->flickerBusy()) {
			errorCode = -32010;
			errorMsg = F("capture busy");
		} else if(!wsAuth) {
			errorCode = -32603;
			errorMsg = F("internal error: no connection state");
		} else if(wsAuth->activeStream) {
			errorCode = -32011;
			errorMsg = F("connection busy with another stream");
		} else {
			auto stream = std::make_shared<FdWsStreamState>();
			stream->socket = &socket;
			stream->lifetime = wsAuth->lifetimeToken;
			auto sink = [stream](const uint16_t* samples, uint32_t count) {
				if(stream->socket == nullptr || stream->lifetime.expired()) {
					return;
				}
				if(!stream->socket->send(reinterpret_cast<const char*>(samples), count * sizeof(uint16_t),
										 WS_FRAME_BINARY)) {
					// Connection can no longer keep up. Close it so the host fails
					// fast instead of waiting for a result that cannot be delivered.
					stream->socket->close();
					stream->socket = nullptr;
					return;
				}
				stream->streamed += count;
			};
			auto completion = [stream]() {
				if(stream->socket == nullptr || stream->lifetime.expired()) {
					return;
				}
				sendFdWsResult(*stream->socket, app.as7341->flickerResult(), stream->streamed);
				stream->socket = nullptr;
			};
			const char* startError = "capture could not be started";
			if(app.as7341->startFlickerCapture(settings, std::move(completion), &startError, std::move(sink))) {
				const uint32_t periodUs = As7341FdCapture::samplePeriodUs(settings.fdTime);
				StaticJsonDocument<384> response;
				response["jsonrpc"] = "2.0";
				response["id"] = requestId;
				JsonObject result = response.createNestedObject("result");
				result["extension_id"] = As7341Extension::id;
				result["state"] = "capturing";
				result["duration_ms"] = settings.durationMs;
				result["gain"] = settings.gain;
				result["fd_time"] = settings.fdTime;
				result["sample_period_us"] = periodUs;
				result["sample_rate_hz"] = 1000000.0 / periodUs;
				result["planned_samples"] = As7341FdCapture::plannedSamples(settings);
				String payload;
				serializeJson(response, payload);
				queueWsPayload(socket, payload.c_str(), payload.length(), true);
				return;
			}
			errorCode = app.as7341->flickerBusy() ? -32010 : -32603;
			errorMsg = startError;
		}
#endif
#if defined(ARCH_HOST) && !defined(SMING_RELEASE)
	} else if(std::strcmp(method, "heap_test") == 0) {
		char result[192];
		if(!app.api || !app.api->handleHostHeapTest(heapTest, result, sizeof(result))) {
			std::strcpy(result, "{\"success\":false,\"error\":\"heap test command failed\"}");
		}
		char payload[320];
		const int length = std::snprintf(payload, sizeof(payload),
										 "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":%s}", requestId, result);
		if(length > 0 && static_cast<size_t>(length) < sizeof(payload)) {
			queueWsPayload(socket, payload, static_cast<size_t>(length), true);
		} else {
			socket.close();
		}
		return;
#endif
	} else if(isSubscribeMethod || isUnsubscribeMethod || isLegacySubscribeMethod || isLegacyUnsubscribeMethod) {
		const bool subscribing = isSubscribeMethod || isLegacySubscribeMethod;
		const bool legacyMethod = isLegacySubscribeMethod || isLegacyUnsubscribeMethod;
		if(legacyMethod && notificationChannel.length() == 0) {
			notificationChannel = F("runtime_info");
		}
		if(notificationChannel != F("runtime_info") && notificationChannel != F("lights")
#if HAS_INA219_EXTENSION
		   && notificationChannel != F("extensions.current-1")
#endif
		) {
			errorCode = -32602;
			errorMsg = F("unknown subscription channel");
		} else {
			if(wsAuth) {
				if(notificationChannel == F("lights")) {
					wsAuth->lightsSubscribed = subscribing;
#if HAS_INA219_EXTENSION
				} else if(notificationChannel == F("extensions.current-1")) {
					wsAuth->currentSubscribed = subscribing;
#endif
				} else {
					wsAuth->runtimeInfoSubscribed = subscribing;
				}
			}
			resultKind = subscribing ? RK_SubTrue : RK_SubFalse;
		}
	} else if(!app.api) {
		errorCode = -32603;
		errorMsg = F("api not initialized");
    } else {
		const bool isColorGetter = (strcmp_P(method, PSTR("color")) == 0) && paramsEmpty;
		const bool isDataMethod = isColorGetter || (strcmp_P(method, PSTR("getColor")) == 0) || isInfoMethod ||
						(strcmp_P(method, PSTR("networks")) == 0) || (strcmp_P(method, PSTR("getNetworks")) == 0);

		if(isDataMethod) {
			// Data handlers always succeed for a known method; result is streamed in phase 2.
			resultKind = RK_Data;
			dataIsInfo = isInfoMethod;
			dataIsColor = isColorGetter || (strcmp_P(method, PSTR("getColor")) == 0);
		} else {
			// Command: execute now (side effects + success/error), stream the envelope after.
			MemoryDataStream paramsStream(std::move(paramsJson));
			if(app.api->dispatchCommandFromStream(methodName, paramsStream, errorMsg, false, -1, true)) {
				resultKind = RK_CommandSuccess;
			} else {
				const bool methodMissing = errorMsg.length() == 0 || errorMsg.indexOf(F("method not implemented")) >= 0;
				if(methodMissing) {
					errorCode = -32601;
					if(errorMsg.length() == 0) {
						errorMsg = String(F("method not implemented: ")) + method;
					}
				} else {
					errorCode = -32000;
				}
			}
		}
    }

	// ---- Phase 2: stream the JSON-RPC envelope --------------------------
	if(resultKind == RK_Data && errorMsg.length() == 0 && app.api != nullptr) {
		if(dataIsColor) {
			String payload;
			if(app.api->renderData(methodName, sparse, payload, requestId, lightSelector)) {
				queueWsPayload(socket, payload.c_str(), payload.length(), true);
				return;
			}
		}
		if(auto dataStream = app.api->renderDataStream(methodName, sparse, requestId, lightSelector)) {
			queueWsStream(socket, std::move(dataStream));
			return;
		}
	}
	{
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		std::unique_ptr<IDataSourceStream> rpcStream;
		if(errorMsg.length()) {
			if(auto update = root.update()) {
				auto error = update.toRpcError();
				error.setCode(errorCode);
				error.setMessage(errorMsg);
				if(challenge.length()) {
					error.setChallenge(challenge);
				}
			}
			rpcStream = codec.renderStream({requestId, JsonRPC::Message::Kind::error, method}, root.asRpcError());
		} else if(resultKind == RK_Authenticated) {
			if(auto update = root.update()) {
				update.toAuthenticateResult().setAuthenticated(true);
			}
			rpcStream = codec.renderStream({requestId, JsonRPC::Message::Kind::result, method}, root.asAuthenticateResult());
		} else if(resultKind == RK_SubTrue || resultKind == RK_SubFalse) {
			if(auto update = root.update()) {
				auto subscription = update.toSubscriptionResult();
				subscription.setSubscribed(resultKind == RK_SubTrue);
				subscription.setChannel(notificationChannel);
			}
			rpcStream = codec.renderStream({requestId, JsonRPC::Message::Kind::result, method}, root.asSubscriptionResult());
		} else if(resultKind == RK_CommandSuccess) {
			if(auto update = root.update()) {
				update.toApiSuccess().setSuccess(true);
			}
			rpcStream = codec.renderStream({requestId, JsonRPC::Message::Kind::result, method}, root.asApiSuccess());
#if HAS_AS7341_EXTENSION
		} else if(resultKind == RK_SpectrumStarted) {
			if(auto update = root.update()) {
				auto started = update.toExtensionSpectrumMeasurementStarted();
				started.setExtensionId(As7341Extension::id);
				started.setValid(false);
			}
			rpcStream = codec.renderStream({requestId, JsonRPC::Message::Kind::result, method},
										 root.asExtensionSpectrumMeasurementStarted());
#endif
		}
		if(rpcStream) {
			queueWsStream(socket, std::move(rpcStream));
		}
	}
}

/*
*	send a websocket broadcast
*/
void ApplicationWebserver::wsSendBroadcast(const char* buffer, size_t length)
{
    for (size_t i = 0; i < webSockets.size(); ++i) {
        if (webSockets[i] != nullptr && webSockets[i]->getState() == eWSCS_Open) {
			queueWsPayload(*webSockets[i], buffer, length);
        }
    }
}

void ApplicationWebserver::wsSendRuntimeInfo(const char* buffer, size_t length)
{
    if(webSockets.isEmpty() || buffer == nullptr || length == 0) {
        return;
    }

    for(unsigned i = 0; i < webSockets.size(); i++) {
        WebsocketConnection* socket = webSockets[i];
        if(socket == nullptr) {
            continue;
        }

        // 1. Verify WebSocket state is active
        if(socket->getState() != eWSCS_Open) {
            continue;
        }

        WsAuthState* wsAuth = static_cast<WsAuthState*>(socket->getUserData());
        if(wsAuth != nullptr && wsAuth->runtimeInfoSubscribed) {
            // Send directly without creating an intermediate String object
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::wsSendRuntimeInfo: " ANSI_COLOR_GREEN "sending runtime info to websocket" ANSI_COLOR_RESET);
			queueWsPayload(*socket, buffer, length);
        }
    }
}

bool ApplicationWebserver::hasRuntimeInfoSubscribers() const
{
	for(unsigned i = 0; i < webSockets.size(); ++i) {
		auto* socket = webSockets[i];
		if(socket != nullptr && socket->getState() == eWSCS_Open) {
			auto* state = static_cast<WsAuthState*>(socket->getUserData());
			if(state != nullptr && state->runtimeInfoSubscribed) {
				return true;
			}
		}
	}
	return false;
}

bool ApplicationWebserver::hasLightSubscribers() const
{
	for(unsigned i = 0; i < webSockets.size(); ++i) {
		auto* socket = webSockets[i];
		if(socket != nullptr && socket->getState() == eWSCS_Open) {
			auto* state = static_cast<WsAuthState*>(socket->getUserData());
			if(state != nullptr && state->lightsSubscribed) {
				return true;
			}
		}
	}
	return false;
}

void ApplicationWebserver::wsSendLightEvent(const char* buffer, size_t length, uint32_t timingId)
{
	for(unsigned i = 0; i < webSockets.size(); ++i) {
		auto* socket = webSockets[i];
		if(socket == nullptr || socket->getState() != eWSCS_Open) {
			continue;
		}
		auto* state = static_cast<WsAuthState*>(socket->getUserData());
		if(state != nullptr && state->lightsSubscribed) {
			queueWsPayload(*socket, buffer, length, false, timingId);
		}
	}
}

unsigned ApplicationWebserver::getHttpActiveConnections() const
{
	// Report the authoritative live connection count (added on accept, removed on
	// destroy — this is what enforces maxConnections). The inherited activeClients
	// counter can drift upward because onClientComplete is not guaranteed to fire
	// for every accepted connection (aborted/reset sockets), which made the debug
	// figure look like an unbounded "connection leak".
	return getConnections().count();
}

unsigned ApplicationWebserver::getWebsocketConnectionCount() const
{
	return webSockets.size();
}

void ApplicationWebserver::start()
{
	if(_init == false) {
		init();
	}
	listen(80);
	_wsPingTimer.initializeMs(WS_PING_INTERVAL_MS, TimerDelegate(&ApplicationWebserver::wsPingAll, this)).start();
	_running = true;
}

void ApplicationWebserver::stop()
{
	_wsPingTimer.stop();
	_infoV1CacheTimer.stop();
	_infoV2CacheTimer.stop();
	_infoV1Cache = nullptr;
	_infoV2Cache = nullptr;
	_infoV1CacheTime = 0;
	_infoV2CacheTime = 0;

	// TcpConnection::close() calls tcp_poll(), which lwIP asserts on for a LISTEN pcb.
	// TcpServer::shutdown() would `delete this`, so close the listener directly.
	if(tcp != nullptr) {
		tcp_arg(tcp, nullptr);
		tcp_accept(tcp, nullptr);
		tcp_close(tcp);
		tcp = nullptr;
	}
	for(auto connection : connections) {
		if(connection != nullptr) {
			connection->setTimeOut(1);
		}
	}
	_running = false;
}

void ApplicationWebserver::wsPingAll()
{
	for(unsigned i = 0; i < webSockets.size(); i++) {
		if(auto socket = webSockets[i]) {
			socket->send("", 0, WS_FRAME_PING);
		}
	}
}

void ApplicationWebserver::ensureSecurityCache()
{
	if(_apiSecuredCache < 0) {
		AppConfig::Root config(*app.cfg);
		_apiSecuredCache = config.security.getApiSecured() ? 1 : 0;
		_apiPasswordCache = config.security.getApiPassword();
	}
}

bool ICACHE_FLASH_ATTR ApplicationWebserver::authenticateExec(HttpRequest& request, HttpResponse& response)
{
	{
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::authenticateExec: " ANSI_COLOR_BLUE "checking general context" ANSI_COLOR_RESET);
		ensureSecurityCache();
		if(_apiSecuredCache == 0)
			return true;
	} // end AppConfig general context

	cdebug_d(APPLICATIONWEBSERVER, "ApplicationWebserver::authenticateExec: " "checking...");

	String userPass = request.getHeader(F("Authorization"));
	if(userPass == String::nullstr) {
		cdebug_d(APPLICATIONWEBSERVER, "ApplicationWebserver::authenticateExec: " "No auth header");
		return false; // header missing
	}

	cdebug_d(APPLICATIONWEBSERVER, "ApplicationWebserver::authenticateExec: " "ApplicationWebserver::authenticated Auth header: %s", userPass.c_str());

	// header in form of: "Basic MTIzNDU2OmFiY2RlZmc="so the 6 is to get to beginning of 64 encoded string
	userPass = userPass.substring(6); //cut "Basic " from start
	if(userPass.length() > 50) {
		return false;
	}

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::authenticateExec: " ANSI_COLOR_BLUE "getting password" ANSI_COLOR_RESET);
	userPass = base64_decode(userPass);
	if(userPass.endsWith(_apiPasswordCache)) {
		return true;
	}
	return false;
}

bool ICACHE_FLASH_ATTR ApplicationWebserver::authenticated(HttpRequest& request, HttpResponse& response)
{
	bool authenticated = authenticateExec(request, response);

	if(!authenticated) {
		response.code = HTTP_STATUS_UNAUTHORIZED;
		response.setHeader(F("WWW-Authenticate"), F("Basic realm=\"RGBWW Server\""));
		response.setHeader(F("401 wrong credentials"), F("wrong credentials"));
		response.setHeader(F("Connection"), F("close"));
		// CORS headers must be present on the 401 too, otherwise a cross-origin
		// browser blocks the response and fetch() rejects before the client can
		// see the 401 and prompt for credentials.
		setCorsHeaders(response);
	}
	return authenticated;
}

String ApplicationWebserver::getApiCodeMsg(API_CODES code)
{
	switch(code) {
	case API_CODES::API_MISSING_PARAM:
		return F("missing param");
	case API_CODES::API_UNAUTHORIZED:
		return F("authorization required");
	case API_CODES::API_UPDATE_IN_PROGRESS:
		return F("update in progress");
	default:
		return F("bad request");
	}
}

void ApplicationWebserver::sendApiResponse(HttpResponse& response, JsonObjectStream* stream, HttpStatus code)
{
	if(!checkHeap(response)) {
		if (stream) {
			delete stream;
			stream = nullptr;
		}
		return;
	}

	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));

	if(code != HTTP_STATUS_OK) {
		response.code = HTTP_STATUS_BAD_REQUEST;
	}
	response.sendDataStream(stream, MIME_JSON);

}

void ApplicationWebserver::sendApiCode(HttpResponse& response, API_CODES code, const String& msg)
{
	sendApiCode(response, code, msg.c_str());
}

void ApplicationWebserver::sendApiCode(HttpResponse& response, API_CODES code, const __FlashStringHelper* msg)
{
	String payload;
	payload.reserve(code == API_CODES::API_UPDATE_IN_PROGRESS ? 512 : 64);
	{
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			if(code == API_CODES::API_SUCCESS) {
				update.toApiSuccess().setSuccess(true);
			} else {
				update.toApiError().setError(msg == nullptr ? getApiCodeMsg(code) : String(msg));
			}
		}
		if(code == API_CODES::API_SUCCESS) {
			codec.renderPayload(root.asApiSuccess(), payload);
		} else {
			codec.renderPayload(root.asApiError(), payload);
		}
	}

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.code = (code == API_CODES::API_SUCCESS) ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST;
	response.setContentType(MIME_JSON);
	response.sendString(payload);
}

void ApplicationWebserver::sendApiCode(HttpResponse& response, API_CODES code, const char* msg)
{
	if(msg == nullptr) {
		sendApiCode(response, code, (const __FlashStringHelper*)nullptr);
		return;
	}

	String payload;
	payload.reserve(code == API_CODES::API_UPDATE_IN_PROGRESS ? 512 : 64);
	{
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			if(code == API_CODES::API_SUCCESS) {
				update.toApiSuccess().setSuccess(true);
			} else {
				update.toApiError().setError(msg == nullptr ? getApiCodeMsg(code) : String(msg));
			}
		}
		if(code == API_CODES::API_SUCCESS) {
			codec.renderPayload(root.asApiSuccess(), payload);
		} else {
			codec.renderPayload(root.asApiError(), payload);
		}
	}

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.code = (code == API_CODES::API_SUCCESS) ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST;
	response.setContentType(MIME_JSON);
	response.sendString(payload);
}

bool ApplicationWebserver::dispatchBodyCommand(HttpRequest& request, const String& method, String& msg)
{
	if(!app.api) {
		msg = F("api not initialized");
		return false;
	}
	int32_t lightSelector = -1;
	if(!parseLightSelector(request.getQueryParameter(F("light")), lightSelector, msg)) {
		return false;
	}

	auto bodyStream = request.getBodyStream();
	if(bodyStream != nullptr) {
		return app.api->dispatchCommandFromStream(method, *bodyStream, msg, true, lightSelector);
	}

	String body = request.getBody();
	if(body.length() == 0) {
		msg = F("could not get HTTP body");
		return false;
	}
	MemoryDataStream mem(std::move(body));
	return app.api->dispatchCommandFromStream(method, mem, msg, true, lightSelector);
}

bool ApplicationWebserver::importConfigBody(HttpRequest& request, HttpResponse& response, ConfigDB::Object& target,
											 const String& noBodyMessage)
{
	auto reportStatus = [&](const ConfigDB::Status& status) {
		if(status || (status.error == ConfigDB::Error::FormatError &&
					  status.code.formatError == ConfigDB::FormatError::NotInSchema)) {
			return true;
		}
		String parseError = F("Invalid JSON: ");
		parseError += status.toString();
		sendApiCode(response, API_CODES::API_BAD_REQUEST, parseError);
		return false;
	};
	auto bodyStream = request.getBodyStream();
	if(bodyStream != nullptr) {
		return reportStatus(target.importFromStream(ConfigDB::Json::format, *bodyStream));
	}
	String body = request.getBody();
	if(body.length() == 0) {
		const String& contentLength = request.headers[HTTP_HEADER_CONTENT_LENGTH];
		const String& contentType = request.headers[HTTP_HEADER_CONTENT_TYPE];
		if(contentLength.length() && contentLength.toInt() > 0) {
			if(contentType.indexOf(F("application/json")) != 0) {
				sendApiCode(response, API_CODES::API_BAD_REQUEST,
						F("Invalid JSON: send Content-Type: application/json"));
			} else {
				sendApiCode(response, API_CODES::API_BAD_REQUEST, F("Invalid JSON: body unavailable"));
			}
		} else {
			sendApiCode(response, API_CODES::API_BAD_REQUEST,
					noBodyMessage.length() ? noBodyMessage.c_str() : (const char*)nullptr);
		}
		return false;
	}
	MemoryDataStream buffered(std::move(body));
	return reportStatus(target.importFromStream(ConfigDB::Json::format, buffered));
}

#if HAS_AS7341_EXTENSION
static const char* fdCaptureStateName(As7341FdCapture::State state)
{
	switch(state) {
	case As7341FdCapture::State::configuring:
		return "configuring";
	case As7341FdCapture::State::capturing:
		return "capturing";
	case As7341FdCapture::State::complete:
		return "complete";
	case As7341FdCapture::State::error:
		return "error";
	default:
		return "idle";
	}
}

bool ApplicationWebserver::renderAs7341(String& payload, bool notification)
{
	if(!app.as7341) return false;
	const auto& reading = app.as7341->result();
	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	{
		auto update = root.update();
		if(!update) return false;
		auto result = update.toExtensionSpectrumReadings();
		result.setExtensionId(As7341Extension::id);
		result.setValid(reading.state == As7341Measurement::State::complete);
		result.setState(static_cast<unsigned>(reading.state));
		result.setError(reading.error);
		uint32_t age = reading.state == As7341Measurement::State::complete ? millis() - reading.completedAt : 0;
		result.setAgeMs(age > 2147483647u ? 2147483647u : age);
		result.data.setF1(reading.channels[0]);
		result.data.setF2(reading.channels[1]);
		result.data.setF3(reading.channels[2]);
		result.data.setF4(reading.channels[3]);
		result.data.setClearLow(reading.channels[4]);
		result.data.setNirLow(reading.channels[5]);
		result.data.setF5(reading.channels[6]);
		result.data.setF6(reading.channels[7]);
		result.data.setF7(reading.channels[8]);
		result.data.setF8(reading.channels[9]);
		result.data.setClearHigh(reading.channels[10]);
		result.data.setNirHigh(reading.channels[11]);
		result.data.setAtime(reading.settings.atime);
		result.data.setAstep(reading.settings.astep);
		result.data.setGain(reading.settings.gain);
	}
	if(notification) {
		return codec.render({0, JsonRPC::Message::Kind::notification, F("extensions.measurement")},
							root.asExtensionSpectrumReadings(), payload);
	}
	return codec.renderPayload(root.asExtensionSpectrumReadings(), payload);
}

void ApplicationWebserver::onAs7341(HttpRequest& request, HttpResponse& response)
{
	const String base = String(F("/extensions/")) + As7341Extension::id;
	const bool start = request.uri.Path == base + F("/start_measurement");
	const bool readings = request.uri.Path == base + F("/readings");
	const bool config = request.uri.Path == base + F("/config");
	const bool fdStart = request.uri.Path == base + F("/flicker_capture");
	const bool fdResults = request.uri.Path == base + F("/flicker_results");
	const bool fdSamples = request.uri.Path == base + F("/flicker_samples");
	if(!preflightRequest(request, response, config ? std::initializer_list<HttpMethod>{HttpMethod::GET, HttpMethod::POST}
												: (start || fdStart) ? std::initializer_list<HttpMethod>{HttpMethod::POST}
												 : std::initializer_list<HttpMethod>{HttpMethod::GET})) return;
	auto reply = [&](HttpStatus status, const String& body) {
		response.code = status;
		response.setContentType(MIME_JSON);
		response.sendString(body);
	};
	if((!start && !readings && !config && !fdStart && !fdResults && !fdSamples) || !app.as7341 ||
	   (!config && !app.as7341->available())) {
		reply(HTTP_STATUS_NOT_FOUND, F("{\"error\":\"extension unavailable\"}"));
		return;
	}
	if(config) {
		auto settings = app.as7341->settings();
		if(request.method == HttpMethod::POST) {
			if(app.as7341->busy()) {
				reply(HTTP_STATUS_CONFLICT, F("{\"error\":\"measurement busy\"}"));
				return;
			}
			StaticJsonDocument<512> doc;
			auto body = request.getBodyStream();
			auto status = body ? deserializeJson(doc, *body) : deserializeJson(doc, request.getBody());
			if(status || !doc.is<JsonObject>() || doc.as<JsonObject>().size() == 0) {
				reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"expected a nonempty settings object\"}"));
				return;
			}
			for(JsonPair entry : doc.as<JsonObject>()) {
				const char* key = entry.key().c_str();
				JsonVariant value = entry.value();
				if(strcmp(key, "enabled") == 0 && value.is<bool>()) settings.enabled = value.as<bool>();
				else if(strcmp(key, "interval_ms") == 0 && value.is<uint32_t>() && value.as<uint32_t>() >= 200 && value.as<uint32_t>() <= 3600000)
					settings.intervalMs = value.as<uint32_t>();
				else if(strcmp(key, "atime") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 255)
					settings.atime = value.as<unsigned>();
				else if(strcmp(key, "astep") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
					settings.astep = value.as<unsigned>();
				else if(strcmp(key, "gain") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 10)
					settings.gain = value.as<unsigned>();
				else {
					reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"unknown or invalid setting\"}"));
					return;
				}
			}
			if(!app.as7341->setSettings(settings)) {
				reply(HTTP_STATUS_INTERNAL_SERVER_ERROR, F("{\"error\":\"settings could not be saved\"}"));
				return;
			}
			settings = app.as7341->settings();
		}
		StaticJsonDocument<256> result;
		result["extension_id"] = As7341Extension::id;
		result["enabled"] = settings.enabled;
		result["interval_ms"] = settings.intervalMs;
		result["atime"] = settings.atime;
		result["astep"] = settings.astep;
		result["gain"] = settings.gain;
		result["available"] = app.as7341->available();
		String payload;
		serializeJson(result, payload);
		reply(HTTP_STATUS_OK, payload);
		return;
	}
	if(start) {
		if(app.as7341->busy()) {
			reply(HTTP_STATUS_CONFLICT, F("{\"error\":\"measurement busy\"}"));
			return;
		}
		if(!app.as7341->start({})) {
			reply(HTTP_STATUS_INTERNAL_SERVER_ERROR, F("{\"error\":\"measurement could not be started\"}"));
			return;
		}
		reply(HTTP_STATUS_ACCEPTED, F("{\"extension_id\":\"spectrum-1\",\"valid\":false}"));
		return;
	}
	if(fdStart) {
		As7341FdCapture::Settings settings{};
		StaticJsonDocument<256> doc;
		auto body = request.getBodyStream();
		const String rawBody = body ? String() : request.getBody();
		auto status = body ? deserializeJson(doc, *body) : deserializeJson(doc, rawBody);
		// An empty body starts a capture with the default settings.
		const bool empty = !body && rawBody.length() == 0;
		if(!empty && (status || !doc.is<JsonObject>())) {
			reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"expected a settings object\"}"));
			return;
		}
		if(!empty) {
			for(JsonPair entry : doc.as<JsonObject>()) {
				const char* key = entry.key().c_str();
				JsonVariant value = entry.value();
				if(strcmp(key, "duration_ms") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
					settings.durationMs = value.as<unsigned>();
				else if(strcmp(key, "gain") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 10)
					settings.gain = value.as<unsigned>();
				else if(strcmp(key, "fd_time") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
					settings.fdTime = value.as<unsigned>();
				else if(strcmp(key, "flash_sigma") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 255)
					settings.flashSigma = value.as<unsigned>();
				else if(strcmp(key, "flash_min_delta") == 0 && value.is<unsigned>() && value.as<unsigned>() <= 65535)
					settings.flashMinDelta = value.as<unsigned>();
				else {
					reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"unknown or invalid capture setting\"}"));
					return;
				}
			}
		}
		if(!As7341FdCapture::validate(settings)) {
			reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"capture settings out of range\"}"));
			return;
		}
		const char* errorMsg = "capture could not be started";
		if(!app.as7341->startFlickerCapture(settings, {}, &errorMsg)) {
			// A spectral measurement no longer blocks the start (the capture is
			// deferred until it finishes); only another capture reports busy.
			const bool busy = app.as7341->flickerBusy();
			StaticJsonDocument<128> error;
			error["error"] = errorMsg;
			String payload;
			serializeJson(error, payload);
			reply(busy ? HTTP_STATUS_CONFLICT : HTTP_STATUS_INTERNAL_SERVER_ERROR, payload);
			return;
		}
		const uint32_t periodUs = As7341FdCapture::samplePeriodUs(settings.fdTime);
		StaticJsonDocument<256> result;
		result["extension_id"] = As7341Extension::id;
		result["state"] = F("capturing");
		result["duration_ms"] = settings.durationMs;
		result["gain"] = settings.gain;
		result["fd_time"] = settings.fdTime;
		result["sample_period_us"] = periodUs;
		result["sample_rate_hz"] = 1000000.0 / periodUs;
		result["planned_samples"] = As7341FdCapture::plannedSamples(settings);
		String payload;
		serializeJson(result, payload);
		reply(HTTP_STATUS_ACCEPTED, payload);
		return;
	}
	if(fdResults) {
		const auto& capture = app.as7341->flickerResult();
		StaticJsonDocument<512> result;
		result["extension_id"] = As7341Extension::id;
		result["state"] = fdCaptureStateName(capture.state);
		result["error"] = capture.error;
		result["sample_count"] = capture.sampleCount;
		result["duration_ms"] = capture.settings.durationMs;
		result["gain"] = capture.settings.gain;
		result["fd_time"] = capture.settings.fdTime;
		result["flash_sigma"] = capture.settings.flashSigma;
		result["flash_min_delta"] = capture.settings.flashMinDelta;
		result["sample_period_us"] = capture.samplePeriodUs;
		if(capture.samplePeriodUs > 0) {
			result["sample_rate_hz"] = 1000000.0 / capture.samplePeriodUs;
		}
		const bool complete = capture.state == As7341FdCapture::State::complete;
		result["age_ms"] = complete ? millis() - capture.completedAt : 0;
		JsonObject stats = result.createNestedObject("stats");
		stats["min"] = capture.stats.minValue;
		stats["max"] = capture.stats.maxValue;
		stats["mean"] = capture.stats.mean;
		stats["stddev"] = capture.stats.stddev;
		stats["flash_count"] = capture.stats.flashCount;
		stats["saturated"] = capture.stats.saturated;
		stats["fifo_overflow"] = capture.stats.fifoOverflow;
		if(capture.debug.valid) {
			// Register snapshot taken when the capture failed (see fd_capture.h).
			JsonObject debug = result.createNestedObject("debug");
			debug["enable"] = capture.debug.enable;
			debug["fd_status"] = capture.debug.fdStatus;
			debug["fifo_level"] = capture.debug.fifoLevel;
		}
		String payload;
		serializeJson(result, payload);
		reply(HTTP_STATUS_OK, payload);
		return;
	}
	if(fdSamples) {
		if(app.as7341->flickerBusy()) {
			reply(HTTP_STATUS_CONFLICT, F("{\"error\":\"capture busy\"}"));
			return;
		}
		const auto& capture = app.as7341->flickerResult();
		const uint16_t* samples = app.as7341->flickerSamples();
		if(samples == nullptr) {
			reply(HTTP_STATUS_CONFLICT, F("{\"error\":\"capture samples were streamed and are not retained\"}"));
			return;
		}
		const uint32_t total = capture.sampleCount;
		uint32_t offset = request.getQueryParameter(F("offset")).toInt();
		int countParam = request.getQueryParameter(F("count")).toInt();
		// Chunked raw readout: the payload stays bounded (<= 256 samples per request).
		uint32_t count = (countParam <= 0 || countParam > 256) ? 256 : uint32_t(countParam);
		if(offset > total) {
			offset = total;
		}
		if(count > total - offset) {
			count = total - offset;
		}
		String payload;
		payload.reserve(96 + count * 6);
		payload += F("{\"extension_id\":\"spectrum-1\",\"offset\":");
		payload += offset;
		payload += F(",\"count\":");
		payload += count;
		payload += F(",\"total\":");
		payload += total;
		payload += F(",\"samples\":[");
		for(uint32_t i = 0; i < count; ++i) {
			if(i > 0) {
				payload += ',';
			}
			payload += samples[offset + i];
		}
		payload += F("]}");
		reply(HTTP_STATUS_OK, payload);
		return;
	}
	String payload;
	if(!renderAs7341(payload, false)) {
		reply(HTTP_STATUS_INTERNAL_SERVER_ERROR, F("{\"error\":\"unable to render measurement\"}"));
		return;
	}
	reply(HTTP_STATUS_OK, payload);
}
#endif

#if HAS_INA219_EXTENSION
bool ApplicationWebserver::renderIna219(String& payload, bool notification)
{
	if(!app.ina219) return false;
	const auto& reading = app.ina219->result();
	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	{
		auto update = root.update();
		if(!update) return false;
		auto result = update.toExtensionCurrentReadings();
		result.setExtensionId(Ina219Extension::id);
		result.setValid(reading.valid);
		result.setError(reading.error);
		uint32_t age = reading.valid ? millis() - reading.completedAt : 0;
		result.setAgeMs(age > 2147483647u ? 2147483647u : age);
		result.setVoltageV(ConfigDB::Number(reading.voltage));
		result.setCurrentA(ConfigDB::Number(reading.current));
		result.setPowerW(ConfigDB::Number(reading.power));
	}
	if(notification) {
		return codec.render({0, JsonRPC::Message::Kind::notification, F("extensions.measurement")},
							root.asExtensionCurrentReadings(), payload);
	}
	return codec.renderPayload(root.asExtensionCurrentReadings(), payload);
}

void ApplicationWebserver::wsSendIna219(const char* buffer, size_t length)
{
	for(unsigned i = 0; i < webSockets.size(); ++i) {
		auto* socket = webSockets[i];
		if(!socket || socket->getState() != eWSCS_Open) continue;
		auto* state = static_cast<WsAuthState*>(socket->getUserData());
		if(state && state->currentSubscribed) queueWsPayload(*socket, buffer, length);
	}
}

void ApplicationWebserver::publishIna219(bool sendWebsocket)
{
	bool subscribed = false;
	for(unsigned i = 0; sendWebsocket && i < webSockets.size(); ++i) {
		auto* socket = webSockets[i];
		if(socket && socket->getState() == eWSCS_Open) {
			auto* state = static_cast<WsAuthState*>(socket->getUserData());
			if(state && state->currentSubscribed) {
				subscribed = true;
				break;
			}
		}
	}
	if(subscribed) {
		String notification;
		if(renderIna219(notification, true)) {
			wsSendIna219(notification.c_str(), notification.length());
		} else {
			cdebug_e(APPLICATIONWEBSERVER, "INA219: unable to render notification");
		}
	}
	if(app.mqttclient.isRunning()) {
		String payload;
		if(renderIna219(payload, false)) app.mqttclient.publishIna219(payload);
		else cdebug_e(APPLICATIONWEBSERVER, "INA219: unable to render MQTT reading");
	}
}

void ApplicationWebserver::onIna219(HttpRequest& request, HttpResponse& response)
{
	const String base = String(F("/extensions/")) + Ina219Extension::id;
	const bool config = request.uri.Path == base + F("/config");
	const bool readings = request.uri.Path == base + F("/readings");
	if(!preflightRequest(request, response, config ? std::initializer_list<HttpMethod>{HttpMethod::GET, HttpMethod::POST}
												 : std::initializer_list<HttpMethod>{HttpMethod::GET})) return;
	auto reply = [&](HttpStatus status, const String& body) {
		response.code = status;
		response.setContentType(MIME_JSON);
		response.sendString(body);
	};
	if((!config && !readings) || !app.ina219 || (readings && !app.ina219->available())) {
		reply(HTTP_STATUS_NOT_FOUND, F("{\"error\":\"extension unavailable\"}"));
		return;
	}
	if(readings) {
		String payload;
		if(!renderIna219(payload, false)) {
			reply(HTTP_STATUS_INTERNAL_SERVER_ERROR, F("{\"error\":\"unable to render measurement\"}"));
			return;
		}
		reply(HTTP_STATUS_OK, payload);
		return;
	}
	auto settings = app.ina219->settings();
	if(request.method == HttpMethod::POST) {
		StaticJsonDocument<512> doc;
		auto body = request.getBodyStream();
		auto status = body ? deserializeJson(doc, *body) : deserializeJson(doc, request.getBody());
		if(status || !doc.is<JsonObject>() || doc.as<JsonObject>().size() == 0) {
			reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"expected a nonempty settings object\"}"));
			return;
		}
		for(JsonPair entry : doc.as<JsonObject>()) {
			const char* key = entry.key().c_str();
			JsonVariant value = entry.value();
			if(strcmp(key, "enabled") == 0 && value.is<bool>()) settings.enabled = value.as<bool>();
			else if(strcmp(key, "address") == 0 && value.is<unsigned>() && value.as<unsigned>() >= 64 && value.as<unsigned>() <= 79)
				settings.address = value.as<unsigned>();
			else if(strcmp(key, "shunt_ohms") == 0 && value.is<double>() && value.as<double>() >= 0.00001 && value.as<double>() <= 1)
				settings.shuntOhms = value.as<double>();
			else if(strcmp(key, "interval_ms") == 0 && value.is<uint32_t>() && value.as<uint32_t>() >= 200 && value.as<uint32_t>() <= 3600000)
				settings.intervalMs = value.as<uint32_t>();
			else {
				reply(HTTP_STATUS_BAD_REQUEST, F("{\"error\":\"unknown or invalid setting\"}"));
				return;
			}
		}
		if(!app.ina219->setSettings(settings)) {
			reply(HTTP_STATUS_INTERNAL_SERVER_ERROR, F("{\"error\":\"settings could not be saved\"}"));
			return;
		}
		settings = app.ina219->settings();
	}
	StaticJsonDocument<256> result;
	result["extension_id"] = Ina219Extension::id;
	result["enabled"] = settings.enabled;
	result["address"] = settings.address;
	result["shunt_ohms"] = settings.shuntOhms;
	result["interval_ms"] = settings.intervalMs;
	result["available"] = app.ina219->available();
	String payload;
	serializeJson(result, payload);
	reply(HTTP_STATUS_OK, payload);
}
#endif

void ApplicationWebserver::onFile(HttpRequest& request, HttpResponse& response)
{
#if HAS_INA219_EXTENSION
	if(request.uri.Path.startsWith(F("/extensions/current-1/"))) {
		onIna219(request, response);
		return;
	}
#endif
#if HAS_AS7341_EXTENSION
	if(request.uri.Path.startsWith(F("/extensions/"))) {
		onAs7341(request, response);
		return;
	}
#endif
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_BLUE "http onFile" ANSI_COLOR_RESET);
	// LittleFS file serving buffers through lwIP — require more free heap than API calls.
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::HEAD}, 8000)) return;

#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		response.setContentType(MIME_TEXT);
		response.code = HTTP_STATUS_SERVICE_UNAVAILABLE;
		response.sendString(F("OTA in progress"));
		return;
	}
#endif
// Use client caching for better performance.
#ifndef NOCACHE
	//response.setCache(86400, true);
	response.setHeader(F("Cache-Control"),F("public, max-age=604800, immutable"));
#endif

	String fileName = request.uri.Path;
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_BLUE "ApplicationWebserver::onFile with uri path=" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET,fileName.c_str());
	if(fileName[0] == '/')
		fileName = fileName.substring(1);
	if(fileName[0] == '.') {
		response.code = HTTP_STATUS_FORBIDDEN;
		return;
	}

	String compressed = fileName + ".gz";
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_BLUE "searching file name " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, compressed.c_str());
	auto v = fileMap[compressed];
	if(v) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_BLUE "found" ANSI_COLOR_RESET);
		response.headers[HTTP_HEADER_CONTENT_ENCODING] = _F("gzip");
	} else {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_GREEN "searching file name %s" ANSI_COLOR_RESET, fileName.c_str());
		v = fileMap[fileName];
		if(!v) {
			// file not found in fileMap, check if it exists in filesystem
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_YELLOW "file %s not found in filemap" ANSI_COLOR_RESET, fileName.c_str());
			if(!app.isFilesystemMounted()) {
				response.setContentType(MIME_TEXT);
				response.code = HTTP_STATUS_INTERNAL_SERVER_ERROR;
				response.sendString(F("No filesystem mounted"));
				return;
			}
			if(!fileExist(fileName) && !fileExist(fileName + ".gz") && WifiAccessPoint.isEnabled()) {
				//if accesspoint is active and we couldn`t find the file - redirect to index
				cdebug_d(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_GREEN "ApplicationWebserver::onFile redirecting" ANSI_COLOR_RESET);
				response.headers[HTTP_HEADER_LOCATION] = F("http://") + WifiAccessPoint.getIP().toString() + "/";
			} else {
#ifndef NOCACHE
			if (fileName == F("index.html") || fileName == F("/")) {
                // Explicitly disable caching for index.html
                response.setHeader(F("Cache-Control"), F("no-store, no-cache, must-revalidate, max-age=0"));
                response.setHeader(F("Pragma"), F("no-cache")); // Legacy HTTP/1.0 fallback
            } else {
                // Static assets (JS/CSS/images with build hashes) can be aggressively cached
                response.setHeader(F("Cache-Control"), F("public, max-age=604800, immutable"));
            }
#endif

				// sendFile with allowGzipFileCheck=true: tries fileName+".gz" first, sets
				// Content-Encoding:gzip, and infers MIME from fileName (not fileName.gz).
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_GREEN "sending file %s with gzip check" ANSI_COLOR_RESET, fileName.c_str());
				response.sendFile(fileName, true);
			}
			return;
		}
	}

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onFile: " ANSI_COLOR_BLUE "found " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " in fileMap" ANSI_COLOR_RESET, String(v.key()).c_str());
	auto stream = std::make_unique<FSTR::Stream>(v.content());
	response.sendDataStream(stream.release(), ContentType::fromFullFileName(fileName));

}
void ApplicationWebserver::onWebapp(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onWebapp: " ANSI_COLOR_BLUE "http onWebapp" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::GET})) return;

	response.headers[HTTP_HEADER_LOCATION] = F("/index.html");
	setCorsHeaders(response);

	response.code = HTTP_STATUS_PERMANENT_REDIRECT;
	response.sendString(F("Redirecting to /index.html"));
}

void ApplicationWebserver::onRedirector(HttpRequest& request, HttpResponse& response)
{
	// OS/browser connectivity probes (generate_204, hotspot-detect, connecttest,
	// nmcheck, ...) hit these paths repeatedly. While the webapp is downloading
	// the heap is scarce, so shed them with 429 to make the client back off
	// instead of driving the device into OOM. Kept deliberately allocation-light:
	// no stream, no body.
	if(app.webappOta.isActive()) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onRedirector: " ANSI_COLOR_YELLOW "webapp download active, shedding probe %s (429)" ANSI_COLOR_RESET, request.uri.Path.c_str());
		response.code = HTTP_STATUS_TOO_MANY_REQUESTS;
		response.setHeader(F("Retry-After"), F("10"));
		response.setHeader(F("Connection"), F("close"));
		return;
	}
	onIndex(request, response);
}

void ApplicationWebserver::onIndex(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onIndex: " ANSI_COLOR_BLUE "http onIndex" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::GET})) return;
#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		response.setContentType(MIME_TEXT);
		response.code = HTTP_STATUS_SERVICE_UNAVAILABLE;
		response.sendString(F("OTA in progress"));
		return;
		void publishTransitionFinished(const String& name, bool requeued = false);
	}
#endif

	bool hasLfsIndex = app.isFilesystemMounted() &&
	     (fileExist(F("index.html")) || fileExist(F("index.html.gz")));

	// Case 1: AP active with no WiFi credentials → serve captive portal
	if(WifiAccessPoint.isEnabled() && !WifiStation.isConnected() && !hasLfsIndex) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onIndex: " ANSI_COLOR_BLUE "serving captive portal" ANSI_COLOR_RESET);
		auto v = fileMap[F("captive.html")];
		if(v) {
			setCorsHeaders(response);
			response.headers[HTTP_HEADER_CACHE_CONTROL] = F("no-store");
			auto stream = std::make_unique<FSTR::Stream>(v.content());
			response.sendDataStream(stream.release(), MIME_HTML);
			return;
		}
	}

	// Case 2: WiFi connected but webapp not yet in LFS → show progress page
	if(WifiStation.isConnected() && !hasLfsIndex) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onIndex: " ANSI_COLOR_BLUE "serving updating page" ANSI_COLOR_RESET);
		// Kick off webapp OTA if not already running
		if(!app.webappOta.isActive()) {
			app.webappOta.checkForUpdate();
		}
		auto v = fileMap[F("updating.html")];
		if(v) {
			setCorsHeaders(response);
			// Must not be cached — the page content changes with firmware and its
			// poll interval is baked in. Heuristic caching would serve a stale copy.
			response.headers[HTTP_HEADER_CACHE_CONTROL] = F("no-store");
			auto stream = std::make_unique<FSTR::Stream>(v.content());
			response.sendDataStream(stream.release(), MIME_HTML);
			return;
		}
	}

	// Normal: LFS webapp is present, redirect to index.html
	response.headers[HTTP_HEADER_LOCATION] = F("/index.html");
	setCorsHeaders(response);
	response.code = HTTP_STATUS_PERMANENT_REDIRECT;
	response.sendString(F("Redirecting to /index.html"));
}

void ApplicationWebserver::onWebappCheck(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onWebappCheck: " ANSI_COLOR_BLUE "http onWebappCheck" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::POST})) return;
	if(!checkHeap(response)) return;

	if(request.method == HttpMethod::POST) {
		if(!app.webappOta.isActive()) {
			app.webappOta.checkForUpdate(true /* ignoreEnabled: manual trigger */);
		}
	}

	// Return current OTA status (same as /webapp_status but cache-busted).
	// Stream directly from a JsonObjectStream to avoid a second serialized
	// String buffer (peak-heap reduction on the low-heap ESP8266 path).
	auto stream = std::make_unique<JsonObjectStream>(512);
	if(!stream) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
		return;
	}
	JsonObject json = stream->getRoot();
	app.webappOta.fillStatusJson(json);

	setCorsHeaders(response);
	response.headers[HTTP_HEADER_CACHE_CONTROL] = F("no-store");
	response.sendDataStream(stream.release(), MIME_JSON);
}

void ApplicationWebserver::onWebappStatus(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onWebappStatus: " ANSI_COLOR_BLUE "http onWebappStatus" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::GET}, 12000)) return;

	unsigned long now = millis();
	// Bypass cache when OTA is idle (terminal state) so updating.html sees the final result immediately.
	bool otaActive = app.webappOta.isActive();
	if(_webappStatusCache.length() == 0 || !otaActive || (now - _webappStatusCacheTime) >= WEBAPP_STATUS_CACHE_MS) {
		DynamicJsonDocument doc(512);
		JsonObject json = doc.to<JsonObject>();
		app.webappOta.fillStatusJson(json);
		_webappStatusCache = String();
		serializeJson(doc, _webappStatusCache);
		_webappStatusCacheTime = now;
	}

	setCorsHeaders(response);
	response.headers[HTTP_HEADER_CONTENT_TYPE] = F("application/json");
	response.sendString(_webappStatusCache);
}

bool ApplicationWebserver::checkHeap(HttpResponse& response)
{
	return checkHeap(response, MINIMUM_HEAP);
}

bool ApplicationWebserver::checkHeap(HttpResponse& response, uint32_t minHeap)
{
	// A zero request means "use the default floor". This matches the
	// documented preflightRequest(minHeap=0) contract and ensures every handler
	// — including those relying on the default — is actually heap-gated.
	if(minHeap == 0) {
		minHeap = MINIMUM_HEAP;
	}
	// While the webapp is downloading, the OTA client and filesystem writes hold
	// a large chunk of heap. Serving additional JSON endpoints (e.g. repeated
	// /info polls from the browser) on top of that pushes the device into OOM —
	// we've observed onInfo drop the connection at ~6.8 KB free and the immediate
	// client retry then crash the allocator. Raise the floor during the download
	// so non-essential requests are shed with 429 (client backs off via
	// Retry-After) instead of being processed into an out-of-memory crash.
	if(app.webappOta.isActive() && minHeap < WEBAPP_OTA_MIN_HEAP) {
		minHeap = WEBAPP_OTA_MIN_HEAP;
	}

	return app.checkHeap(minHeap);
}

/**
 * @brief Helper to handle standard checks: Heap, CORS(Options), Method allow-list, Global Auth
 *
 * @param minHeap Optional minimum heap required (default 0 loops back to _minimumHeap)
 * @return true if request is valid and should proceed. false if response handled (e.g. error or options)
 */
bool ApplicationWebserver::preflightRequest(HttpRequest& request, HttpResponse& response,
												 std::initializer_list<HttpMethod> allowedMethods, uint32_t minHeap)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "%d %s" ANSI_COLOR_RESET, (int)request.method, request.uri.Path.c_str());
	const HttpMethod reqMethod = request.method;

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "checking heap..." ANSI_COLOR_RESET);
    // 1. Heap Check
	if (!checkHeap(response, minHeap)) {
    	setCorsHeaders(response);
		response.code = HTTP_STATUS_TOO_MANY_REQUESTS;

			// Smart backoff: scale based on how far we are below threshold
			// If OTA is active, wait longer to avoid hammering during download
			// Otherwise, backoff increases with severity of heap shortage
			const char* retryAfterHeader;
			if(app.webappOta.isActive()) {
				retryAfterHeader = "30";  // OTA download: give 30 seconds
			} else {
				// Scale backoff: 4s for slightly low, 10s for critically low
				uint32_t freeHeap = app.getFreeHeapSize();
				if(freeHeap < (minHeap / 2)) {
					retryAfterHeader = "10";  // Critical: wait 10 seconds
				} else if(freeHeap < (minHeap * 3 / 4)) {
					retryAfterHeader = "5";   // Moderate: wait 6 seconds
				} else {
					retryAfterHeader = "2";   // Light: wait 4 seconds
				}
			}

			response.setHeader(F("Retry-After"), retryAfterHeader);
			cdebug_e(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_RED "Not enough heap free, rejecting request. Free heap: " ANSI_COLOR_CYAN "%u" ANSI_COLOR_RED " bytes" ANSI_COLOR_RESET, app.getFreeHeapSize());
			return false;
	}

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "heap check passed, checking OPTIONS..." ANSI_COLOR_RESET);
   // 2. CORS Preflight (OPTIONS) - Must handle this before method check or Auth
    if(reqMethod == HttpMethod::OPTIONS) {
        setCorsHeaders(response);
        sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
        cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "Handled OPTIONS preflight (generic)" ANSI_COLOR_RESET);
        return false; // Handled, stop processing
    }
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "OPTIONS check passed, checking method..." ANSI_COLOR_RESET);
    // 3. Method validation
    bool methodAllowed = false;

    cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "Method check passed, checking authentication..." ANSI_COLOR_RESET);
    for(auto m : allowedMethods) {
		if(reqMethod == m) {
            methodAllowed = true;
            break;
        }
    }

    if(!methodAllowed) {
        setCorsHeaders(response);
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("Method not allowed"));
        return false;
    }

    // 4. Global Authentication
    // Responds with 401 if security is enabled and auth fails
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_BLUE "Checking authentication..." ANSI_COLOR_RESET);
    if(!authenticated(request, response)) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::preflightRequest: " ANSI_COLOR_RED "%d %s - Authentication failed" ANSI_COLOR_RESET, (int)request.method, request.uri.Path.c_str());
        return false;
    }

    // 5. Set cache-control headers and CORS headers only if all checks pass
    // This prevents committed response headers from interfering with error responses downstream
    response.setHeader(F("Cache-Control"), F("no-cache, no-store, must-revalidate"));
    response.setHeader(F("Pragma"), F("no-cache"));
    response.setHeader(F("Expires"), F("0"));
    setCorsHeaders(response);
    return true;
}

/*
 * Captures every user-authored network-store setting. Values the firmware
 * persists on its own are deliberately excluded (network.mdns is written
 * from AppWIFI::_STAConnected, telemetry.num_reboots is a counter), so an
 * automatic write can never look like a deliberate user save. onConfig
 * compares this before/after an import to decide whether a POST changed
 * network settings and the stale pre-migration backup may be dropped (see
 * migrateLegacyHaMqttConfig in application.cpp).
 *
 * Note: keep this outside the source regions that
 * tests/websocket_output_test.py extracts and compiles standalone; it
 * depends on AppConfig, which is unavailable in that harness.
 */
static String networkConfigFingerprint()
{
	AppConfig::Network network(*app.cfg);
	String fp;
	fp += network.connection.getDhcp() ? '1' : '0';
	fp += '\n';
	fp += network.connection.getIp();
	fp += '\n';
	fp += network.connection.getNetmask();
	fp += '\n';
	fp += network.connection.getGateway();
	fp += '\n';
	fp += network.ap.getSsid();
	fp += '\n';
	fp += network.ap.getPassword();
	fp += '\n';
	fp += network.ap.getSecured() ? '1' : '0';
	fp += '\n';
	fp += network.mqtt.getEnabled() ? '1' : '0';
	fp += '\n';
	fp += network.mqtt.getServer();
	fp += '\n';
	fp += String(network.mqtt.getPort());
	fp += '\n';
	fp += network.mqtt.getUsername();
	fp += '\n';
	fp += network.mqtt.getPassword();
	fp += '\n';
	fp += network.mqtt.getTopicBase();
	fp += '\n';
	fp += network.ntp.getEnabled() ? '1' : '0';
	fp += '\n';
	fp += network.ntp.getServer();
	fp += '\n';
	fp += String(network.ntp.getInterval());
	fp += '\n';
	fp += network.rsyslog.getEnabled() ? '1' : '0';
	fp += '\n';
	fp += network.rsyslog.getHost();
	fp += '\n';
	fp += String(network.rsyslog.getPort());
	fp += '\n';
	fp += network.telemetry.getStatsEnabled() ? '1' : '0';
	fp += '\n';
	fp += network.telemetry.getLogEnabled() ? '1' : '0';
	fp += '\n';
	fp += network.telemetry.getUrl();
	fp += '\n';
	fp += network.telemetry.getUser();
	fp += '\n';
	fp += network.telemetry.getPassword();
	return fp;
}

void ApplicationWebserver::onConfig(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "onConfig" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::POST, HttpMethod::GET}, 12000)) return;

#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif



	if(request.method == HttpMethod::POST) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "======================\nHTTP POST request received, " ANSI_COLOR_RESET);
		app.telemetryClient.log(F("onConfig POST"));
		// Invalidate the cached security flag so any password/secured changes take effect immediately.
		_apiSecuredCache = -1;

		/* ConfigDB importFomStream */
		String oldIP, oldSSID, oldDeviceName, oldCurrentPinConfigName, oldSyslogHost;
		bool mqttEnabled, dhcpEnabled,oldSyslogEnabled,oldTelemetryEnabled;
		int oldColorMode,oldSyslogPort;
		{
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig storing old settings" ANSI_COLOR_RESET);
			app.telemetryClient.log(F("onConfig storing old settings"));
			AppConfig::Network network(*app.cfg);
			oldIP = network.connection.getIp();
			oldSSID = network.ap.getSsid();
			mqttEnabled = network.mqtt.getEnabled();
			oldSyslogEnabled=network.rsyslog.getEnabled();
			oldTelemetryEnabled=network.telemetry.getStatsEnabled();
			oldSyslogPort=network.rsyslog.getPort();
			oldSyslogHost=network.rsyslog.getHost();
			dhcpEnabled=network.connection.getDhcp();
		}
		{
			AppConfig::General general(*app.cfg);
			oldDeviceName=general.getDeviceName();
			oldCurrentPinConfigName=general.getCurrentPinConfigName();
		}

		{
			AppConfig::Color color(*app.cfg);
			oldColorMode=color.getColorMode();
			// TODO: Store other color settings if needed
		}

		auto bodyStream = request.getBodyStream();
		if(bodyStream) {
			const String oldNetworkFingerprint = networkConfigFingerprint();
			ConfigDB::Status status = app.cfg->importFromStream(ConfigDB::Json::format, *bodyStream);
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "config api error " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET,status.toString().c_str());
			if(status && networkConfigFingerprint() != oldNetworkFingerprint) {
				// The user deliberately changed network settings: drop any
				// stale pre-migration backup so this configuration wins over
				// the parked original on the next boot (see
				// migrateLegacyHaMqttConfig in application.cpp).
				fileDelete(F(configDB_PATH "/network.json.bak"));
			}

			/*********************************
             * TODO
             * - if network settings changed (ip config, default gateway, netmask, ssid, hostname(?) ) -> reboot
             * - if mqtt settings changed to enabled -> start mqtt
             *   - if mqtt broker changed -> reconnect
             *   - if mqtt topic changed -> resubscribe
             *   - if mqtt master/secondary changed -> resubscribe to master/secondary topics where necessary
             * - if mqtt settings changed to disabled -> stop mqtt if possile, otherwise reboot
             * - if color setttings changed - reconfigure controller (see below)
             **********************************/

			// bool restart = root[F("restart")] | false;


			String newIP, newSSID, newDeviceName, newCurrentPinConfigName, newSyslogHost;
			bool newMqttEnabled,newDhcpEnabled,newSyslogEnabled, newTelemetryEnabled;
			int newColorMode,newSyslogPort;
			{
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig getting new settings" ANSI_COLOR_RESET);
				app.telemetryClient.log(F("onConfig getting new settings"));
				AppConfig::Network network(*app.cfg);
				newIP = network.connection.getIp();
				newSSID = network.ap.getSsid();
				newMqttEnabled = network.mqtt.getEnabled();
				newDhcpEnabled=network.connection.getDhcp();
				newSyslogEnabled=network.rsyslog.getEnabled();
				newTelemetryEnabled=network.telemetry.getStatsEnabled();
				newSyslogHost=network.rsyslog.getHost();
				newSyslogPort=network.rsyslog.getPort();
			}
			{
				AppConfig::General general(*app.cfg);
				newDeviceName=general.getDeviceName();
				newCurrentPinConfigName=general.getCurrentPinConfigName();
			}
			{
				AppConfig::Color color(*app.cfg);
				newColorMode=color.getColorMode();
			}

			/*
			*
			* handle ip address change - this will require the controller to reboot
			* this only happens if the user configures a new fixed ip address, so they
			* are expectd to know that and reconnect to the new address (or the old
			* dns / mDNS name, once updated )
			*
			*/
			if(oldIP != newIP) {
				//if (restart) {
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig ip settings changed - rebooting" ANSI_COLOR_RESET);
				app.telemetryClient.log(F("onConfig ip settings changed - rebooting"));
				String msg = F("new IP, ")+newIP;
				app.wsBroadcast(F("notification"), msg);
				app.telemetryClient.log(msg);
				app.delayedCMD(F("restart"), 3000); // wait 3s to first send response
			}

			/*
			*
			* handle wifi ssid change - this will require the controller to reboot
			* this is a bit more tricky than the ip address change as we don't know
			* what new ip address the controller will get once connecting to a new
			* wifi network.
			* not sure if much can be done about it - maybe
			* todo: see if we can connect to the new wifi, record the ip -address, go back to
			* the old wifi, send the new address to the frontend using websocket and then reboot. This would allow the frontend to automatically reconnect to the new address after the controller has rebooted and connected to the new wifi. But it is a bit of a hassle to implement and test, so for now we just reboot and expect the user to reconnect manually using the new ip address or dns / mDNS name.
			*
			*/
			if(oldSSID != newSSID) {
				//
				if(WifiAccessPoint.isEnabled()) {
					cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig wifiap settings changed - rebooting" ANSI_COLOR_RESET);
					app.telemetryClient.log(F("onConfig wifiap settings changed - rebooting"));
					// report the fact that the system will restart to the frontend
					String msg = F("new SSID, ")+newSSID;
					app.wsBroadcast(F("notification"), msg);
					app.telemetryClient.log(msg);
					app.delayedCMD(F("restart"), 3000); // wait 3s to first send response
				}
			}

			/*
			*
			* mqtt changes - those will be handled on the fly
			*
			*/
			if(mqttEnabled != newMqttEnabled) {
				if(newMqttEnabled) {
					if(!app.mqttclient.isRunning()) {
						cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig mqtt settings changed - starting mqtt" ANSI_COLOR_RESET);
						app.telemetryClient.log(F("onConfig mqtt settings changed - starting mqtt"));
						app.mqttclient.start();
					}
				} else {
					if(app.mqttclient.isRunning()) {
						cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig mqtt settings changed - stopping mqtt" ANSI_COLOR_RESET);
						app.telemetryClient.log(F("onConfig mqtt settings changed - stopping mqtt"));
						app.mqttclient.stop();
					} else {
						cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "mqttclient was not running, no need to stop" ANSI_COLOR_RESET);
					}
				}

			}

			/*
			*
			* telemetry changes - those will be handled on the fly
			*
			*/
			if(newTelemetryEnabled!=oldTelemetryEnabled){
				if(newTelemetryEnabled){
					cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig telemetry settings changed - starting telemetry" ANSI_COLOR_RESET);
					app.telemetryClient.start();
				}else{
					cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig telemetry settings changed - stopping telemetry" ANSI_COLOR_RESET);
					app.telemetryClient.stop();
				}
			}

			/*
			*
			* DHCP changes - if DHCP is enabled we can just switch to DHCP,
			* if DHCP is disabled we need to reboot to apply the new static ip settings
			*
			*/
			if(newDhcpEnabled!=dhcpEnabled){
				if(newDhcpEnabled){
					WifiStation.enableDHCP(true);
				}else{
					cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig ip settings changed - rebooting" ANSI_COLOR_RESET);
					app.telemetryClient.log(F("onConfig ip settings changed - rebooting"));
					String msg = F("new IP, ")+newIP;
					app.wsBroadcast(F("notification"), msg);
					app.telemetryClient.log(msg);
					app.delayedCMD(F("restart"), 3000); // wait 3s to first send response
				}
			}

			/*
			*
			* pin config changes - those will require a reboot
			*
			*/
			if(oldCurrentPinConfigName!=newCurrentPinConfigName){
				String msg = F("Channel config has changed - rebooting ");
				app.wsBroadcast(F("notification"), msg);
				app.telemetryClient.log(msg);
				app.delayedCMD(F("restart"),1000);
			}

			/*
			*
			* device name changes - change all necessary services on the fly and send notification
			* to frontend, no reboot required
			*
			*/
			if(oldDeviceName!=newDeviceName){
				String msg = F("device name change, old Device Name: ")+oldDeviceName+F(", new Device Name: ")+newDeviceName;
				AppConfig::Network::OuterUpdater network(*app.cfg);
				network.mdns.setName(app.sanitizeName(newDeviceName));
				app.wsBroadcast(F("notification"), msg);
				app.telemetryClient.log(msg);
				app.mdnsService.setHostname(newDeviceName);
				//app.delayedCMD(F("restart"),1000);
			}

			/*
			*
			* syslog changes - those will be handled on the fly
			*
			*/
			const bool syslogTargetChanged = oldSyslogHost != newSyslogHost || oldSyslogPort != newSyslogPort;
			const bool syslogEnabledChanged = oldSyslogEnabled != newSyslogEnabled;
			if(syslogTargetChanged || syslogEnabledChanged) {
#ifndef SMING_RELEASE
				if(!app.udpSyslogStream.reconfigure(newSyslogHost, newSyslogPort, newSyslogEnabled)) {
					cdebug_w(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_YELLOW "ApplicationWebserver::onConfig could not reconfigure UDP syslog target" ANSI_COLOR_RESET);
				}
#endif
			}

			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE ", " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET,newColorMode,oldColorMode);
			if (newColorMode!=oldColorMode){
				// color Mode has been updated, requires reconfiguration, will restart for now
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "ApplicationWebserver::onConfig color settings changed - restarting" ANSI_COLOR_RESET);
				app.telemetryClient.log(F("onConfig color settings changed - restarting"));
				String msg=F("Color Mode changed");
				app.wsBroadcast(F("notification"), msg);
				app.telemetryClient.log(msg);
				app.delayedCMD(F("restart"), 1000); // wait 1s to first send response
			}


			//bodyStream->seekOrigin(0,SeekOrigin::Start);
			//app.wsBroadcast(F("config"),bodyStream->moveString());
			/* ConfigDB ToDo
            if (color_updated) {
                debug_d("ApplicationWebserver::onConfig color settings changed - refreshing");

                //refresh settings
                app.rgbwwctrl.setup();

                //refresh current output
                app.rgbwwctrl.refresh();

            }
            */

			// Security settings may have changed (apiSecured/password), refresh lazily on next request.
			_apiSecuredCache = -1;
			_apiPasswordCache = String::nullstr;

			sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
		} else {
			//CofigDB provide correct error message

			// debug_i(ANSI_COLOR_BLUE "config api error " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET,error_msg.c_str());
			//JsonObject root = doc.as<JsonObject>();
			//sendApiCode(response, API_CODES::API_MISSING_PARAM, error_msg);
			sendApiCode(response, API_CODES::API_MISSING_PARAM);
		}

	} else {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfig: " ANSI_COLOR_BLUE "onConfig GET" ANSI_COLOR_RESET);
		/*
         * /config GET
         */
		app.telemetryClient.log(F("onConfig GET"));

		auto configStream = app.cfg->createExportStream(ConfigDB::Json::format);
		response.sendDataStream(configStream.release(), MIME_JSON);
	}
}

void ApplicationWebserver::onApiDocs(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::HEAD})) {
		return;
	}
	response.setHeader(F("Cache-Control"), F("no-cache"));
	response.sendDataStream(new FSTR::Stream(api_docs), MIME_HTML);
}

void ApplicationWebserver::onOpenApi(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::HEAD})) {
		return;
	}
	response.setHeader(F("Cache-Control"), F("no-cache"));
	response.headers[HTTP_HEADER_CONTENT_ENCODING] = F("gzip");
	response.sendDataStream(new FSTR::Stream(api_openapi), MIME_JSON);
}

#if FADE_TIMING_DIAGNOSTICS && defined(ARCH_ESP32)
void ApplicationWebserver::onFadeTiming(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::POST})) return;
	if(request.method == HttpMethod::POST) {
		int32_t light;
		String error;
		if(!parseLightSelector(request.getQueryParameter(F("light")), light, error) || light < 0 ||
		   app.getLight(light, error) == nullptr) {
			sendApiCode(response, API_CODES::API_BAD_REQUEST, "Select an existing light");
			return;
		}
		const String service = request.getQueryParameter(F("service"));
		if(service.length() && service != F("0") && service != F("1")) {
			sendApiCode(response, API_CODES::API_BAD_REQUEST, "service must be 0 or 1");
			return;
		}
		FadeTiming::start(light, service == F("1"));
		sendApiCode(response, API_CODES::API_SUCCESS);
		return;
	}
	auto stream = new MemoryDataStream();
	if(request.getQueryParameter(F("tasks")) == F("1")) {
		const String account = request.getQueryParameter(F("account"));
		if(account.length() && account != F("0") && account != F("1")) {
			delete stream;
			sendApiCode(response, API_CODES::API_BAD_REQUEST, "account must be 0 or 1");
			return;
		}
		if(!FadeTiming::exportTasks(*stream, account == F("1"))) {
			delete stream;
			sendApiCode(response, API_CODES::API_BAD_REQUEST, "Task runtime statistics unavailable");
			response.code = HTTP_STATUS_INTERNAL_SERVER_ERROR;
			return;
		}
		response.sendDataStream(stream, F("text/csv"));
		return;
	}
	FadeTiming::exportCsv(*stream);
	response.sendDataStream(stream, F("text/csv"));
}
#endif

void ApplicationWebserver::onCatalog(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::GET, HttpMethod::HEAD})) {
		return;
	}
	response.setHeader(F("Cache-Control"), F("no-cache"));
	if(fileExist(F("hardware-catalog.json.gz"))) {
		response.sendFile(F("hardware-catalog.json"), true);
		return;
	}
	response.headers[HTTP_HEADER_CONTENT_ENCODING] = F("gzip");
	auto stream = app.hardwareCatalogSeedStream();
	response.sendDataStream(stream.release(), MIME_JSON);
}

void ApplicationWebserver::onInfo(HttpRequest& request, HttpResponse& response){
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onInfo: " ANSI_COLOR_BLUE "ApplicationWebserver::onInfo" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, { HttpMethod::GET },app.ota.isProccessing() ? 10000 : 0)) return;

	// Build params from query string
	DynamicJsonDocument paramsDoc(64);
	JsonObject params = paramsDoc.to<JsonObject>();
	String versionParam = request.getQueryParameter(F("V"));
	if(!versionParam.length()) {
		versionParam = request.getQueryParameter(F("v"));
	}
	if(versionParam.length()) {
		params[F("V")] = versionParam;
	}
	String sparseParam = request.getQueryParameter(F("sparse"));
	if(!sparseParam.length()) {
		sparseParam = request.getQueryParameter(F("S"));
	}
	if(!sparseParam.length()) {
		sparseParam = F("1");
	}
	params[F("sparse")] = sparseParam;
	const bool sparse = !(sparseParam == "0" || sparseParam == "false" || sparseParam == "FALSE" || sparseParam == "off" ||
				sparseParam == "OFF" || sparseParam == "no" || sparseParam == "NO");
	const uint32_t infoHeapSnapshot = app.getFreeHeapSize();
	const bool isV2 = versionParam == "2";
	const bool useSparseCache = sparse;
	String* cachePayload = isV2 ? &_infoV2Cache : &_infoV1Cache;
	unsigned long* cacheTime = isV2 ? &_infoV2CacheTime : &_infoV1CacheTime;
	const unsigned long nowMs = millis();

	// Frequent UI polling can trigger repeated ConfigDB store opens;
	// use a short cache window to lower pressure on FS/event queue.
	if(useSparseCache && !app.ota.isProccessing() && cachePayload->length() > 0 && (nowMs - *cacheTime) < INFO_CACHE_MS) {
		setCorsHeaders(response);
		response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
		response.code = HTTP_STATUS_OK;
		response.setContentType(MIME_JSON);
		response.sendString(*cachePayload);
		return;
	}

	String payload;
	payload.reserve(isV2 ? INFO_DOC_CAPACITY_V2 : INFO_DOC_CAPACITY_V1);
	app.api->renderData(F("info"), params, payload);
	if(!appendEventQueueHealth(payload)) {
		response.code = HTTP_STATUS_INTERNAL_SERVER_ERROR;
		return;
	}

	if(useSparseCache && !app.ota.isProccessing()) {
		*cachePayload = payload;
		*cacheTime = millis();
		Timer& cacheTimer = isV2 ? _infoV2CacheTimer : _infoV1CacheTimer;
		cacheTimer.initializeMs(INFO_CACHE_MS, [cachePayload, cacheTime]() {
			*cachePayload = nullptr;
			*cacheTime = 0;
		}).startOnce();
	}

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.code = HTTP_STATUS_OK;
	response.setContentType(MIME_JSON);
	response.sendString(payload);
}


void ApplicationWebserver::onColorGet(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColorGet: " ANSI_COLOR_BLUE "onColorGet" ANSI_COLOR_RESET);

	String error;
	int32_t lightSelector = -1;
	if(!parseLightSelector(request.getQueryParameter(F("light")), lightSelector, error)) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, error);
		return;
	}
	String payload;
	payload.reserve(256);
	if(!app.api->renderData(F("color"), true, payload, -1, lightSelector, &error)) {
		if(error.length() == 0) {
			error = F("Failed to render color response");
		}
		sendApiCode(response, API_CODES::API_BAD_REQUEST, error);
		return;
	}

	response.code = HTTP_STATUS_OK;
	response.setContentType(MIME_JSON);
	response.sendString(payload);

}

/**
 * @brief Handles the HTTP POST request for updating the color.
 *
 * This function is responsible for processing the HTTP POST request and updating the color based on the received body.
 * If the body is empty, it sends a bad request response with the message "no body".
 * If the color update is successful, it sends a success response.
 * If the color update fails, it sends a bad request response with the corresponding error message.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onColorPost(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColorPost: " ANSI_COLOR_BLUE "onColorPost" ANSI_COLOR_RESET);

	String msg;
	const bool ok = dispatchBodyCommand(request, F("color"), msg);

	if(!ok) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColorPost: " ANSI_COLOR_BLUE "received color update with message " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, msg.c_str());
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	} else {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColorPost: " ANSI_COLOR_BLUE "received color update with message " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, msg.c_str());
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	}
}

/**
 * @brief Handles the color request from the client.
 *
 * This function is responsible for handling the color request from the client.
 * It checks for authentication, handles OTA update in progress, sets the necessary headers,
 * and delegates the request to the appropriate handler based on the HTTP method.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onColor(HttpRequest& request, HttpResponse& response){
	if(!preflightRequest(request, response, {HttpMethod::POST, HttpMethod::GET})) return;
#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColor: " ANSI_COLOR_BLUE "received /color request" ANSI_COLOR_RESET);

	bool error = false;
	if(request.method == HttpMethod::POST) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColor: " ANSI_COLOR_BLUE "POST" ANSI_COLOR_RESET);
		ApplicationWebserver::onColorPost(request, response);
	} else if(request.method == HttpMethod::GET) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColor: " ANSI_COLOR_BLUE "GET" ANSI_COLOR_RESET);
		ApplicationWebserver::onColorGet(request, response);
	} else {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onColor: " ANSI_COLOR_BLUE "found unimplementd http_method " ANSI_COLOR_CYAN "%i" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, (int)request.method);
	}
}

/**
 * @brief Checks if a string is printable.
 *
 * This function checks if a given string is printable, i.e., if all characters in the string
 * have ASCII values greater than or equal to 0x20 (space character).
 *
 * @param str The string to be checked.
 * @return True if the string is printable, false otherwise.
 */
bool ApplicationWebserver::isPrintable(const String& str)
{
	for(unsigned int i = 0; i < str.length(); ++i) {
		char c = str[i];
		if(c < 0x20)
			return false;
	}
	return true;
}

/**
 * @brief Handles the HTTP request for retrieving network information.
 *
 * This function is responsible for handling the HTTP GET request for retrieving network information.
 * It checks if the request is authenticated and if OTA update is in progress. If not, it returns the
 * available networks along with their details such as SSID, signal strength, and encryption method.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onNetworks(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onNetworks: " ANSI_COLOR_BLUE "onNetworks" ANSI_COLOR_RESET);
	if(!preflightRequest(request, response, {HttpMethod::GET})) return;
#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif

	String payload;
	payload.reserve(512);
	app.api->renderData(F("networks"), JsonObject(), payload);

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.code = HTTP_STATUS_OK;
	response.setContentType(MIME_JSON);
	response.sendString(payload);

}

/**
 * @brief Handles the "onScanNetworks" request from the webserver.
 *
 * This function is responsible for handling the "onScanNetworks" request from the webserver.
 * It checks if the request is authenticated, if OTA update is in progress, and if the request method is HTTP POST.
 * If all conditions are met, it initiates a network scan and sends a success response.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onScanNetworks(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

    /*
	if(!checkHeap(response)) {
		return;
	}
	if(!authenticated(request, response)) {
		return;
	}
    */

#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif

    /*
	if(request.method != HttpMethod::POST) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("not HTTP POST"));
		return;
	}
    */
	if(!app.network.isScanning()) {
		app.network.scan(false);
	}

	sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
}

/**
 * @brief Handles the HTTP connection event.
 *
 * This function is called when a client connects to the web server.
 * It performs authentication, checks for ongoing OTA updates, and handles HTTP requests.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onConnect(HttpRequest& request, HttpResponse& response)
{
	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConnect: " ANSI_COLOR_BLUE "onConnect" ANSI_COLOR_RESET);
    if(!preflightRequest(request, response, {HttpMethod::POST, HttpMethod::GET})) return;

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConnect: " ANSI_COLOR_BLUE "passed checks" ANSI_COLOR_RESET);
#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif

	if(request.method == HttpMethod::POST) {
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConnect: " ANSI_COLOR_BLUE "is POST" ANSI_COLOR_RESET);
		String ssid;
		String password;
		{
			Jsonrpc::Root root(rpcCodec().db());
			auto update = root.update();
			if(!update) {
				sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
				return;
			}
			auto connectRequest = update.toConnectRequest();
			if(!importConfigBody(request, response, connectRequest, F("could not get HTTP body"))) {
				return;
			}
			ssid = connectRequest.getSsid();
			password = connectRequest.getPassword();
		}
		if(ssid.length() > 0) {
			cdebug_d(APPLICATIONWEBSERVER, "ApplicationWebserver::onConnect: " "ssid %s - pass %s", ssid.c_str(), password.c_str());
			app.network.connect(ssid, password, true);
			sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
			return;

		} else {
			sendApiCode(response, API_CODES::API_MISSING_PARAM);
			return;
		}
	} else {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			auto result = update.toConnect().toConnectResult();
			CONNECTION_STATUS status = app.network.get_con_status();
			result.setStatus(int(status));
			if(status == CONNECTION_STATUS::ERROR) {
				result.setError(app.network.get_con_err_msg());
			} else if(status == CONNECTION_STATUS::CONNECTED) {
				// return connected
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConnect: " ANSI_COLOR_BLUE "wifi connected, checking if dhcp enabled" ANSI_COLOR_RESET);
				AppConfig::Network network(*app.cfg);

				if(network.connection.getDhcp()) {
					result.setIp(WifiStation.getIP().toString());
				} else {
					result.setIp(network.connection.getIp());
				}
				result.setDhcp(network.connection.getDhcp() ? F("True") : F("False"));
				result.setSsid(WifiStation.getSSID());
			}
		}

		String payload;
		if(!codec.renderPayload(root.asConnect().asConnectResult(), payload)) {
			sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
			return;
		}

		if(!checkHeap(response)) {
			return;
		}
		setCorsHeaders(response);
		response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
		response.setContentType(MIME_JSON);
		response.sendString(payload);
	}
}

/**
 * @brief Handles the system request from the client.
 *
 * This function is responsible for handling the system request from the client. It performs the following tasks:
 * - Checks if the client is authenticated.
 * - Checks if an OTA update is in progress (only for ESP8266 architecture).
 * - Handles HTTP OPTIONS request by setting the cross-domain origin header and sending a success API code.
 * - Handles HTTP POST request by processing the request body and executing the specified command.
 * - Sends the appropriate API code response based on the success or failure of the request.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onSystemReq(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

/*
#ifdef ARCH_ESP8266
	if(app.ota.isProccessing()) {
		sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
		return;
	}
#endif
*/
	if(!app.api) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("api not initialized"));
		return;
	}

	String cmd;
	String enable;
	String clearOta;
	{
		Jsonrpc::Root root(rpcCodec().db());
		auto update = root.update();
		if(!update) {
			sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
			return;
		}
		auto systemRequest = update.toSystemRequest();
		if(!importConfigBody(request, response, systemRequest, F("could not get HTTP body"))) {
			return;
		}
		cmd = systemRequest.getCmd();
		enable = systemRequest.getEnable();
		clearOta = systemRequest.getClearOTA();
	}

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onSystemReq: " ANSI_COLOR_BLUE "ApplicationWebserver::onSystemReq" ANSI_COLOR_RESET);
	String errorMsg;
	const bool ok = cmd.length() > 0 ? app.api->dispatchSystemCommand(cmd, enable, clearOta, errorMsg) :
											 (errorMsg = F("missing cmd"), false);

	setCorsHeaders(response);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_MISSING_PARAM, errorMsg);
	}
}

/**
 * @brief Handles the update request from the client.
 *
 * This function is responsible for handling the update request from the client.
 * It performs authentication, checks the request method, and processes the update request.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onUpdate(HttpRequest& request, HttpResponse& response)
{
	if(!checkHeap(response)) {
		return;
	}
	if(!authenticated(request, response)) {
		return;
	}

#ifdef ARCH_HOST
	sendApiCode(response, API_CODES::API_BAD_REQUEST, F("not supported on Host"));
	return;
#else
	if(request.method == HttpMethod::OPTIONS) {
		// probably a CORS request
		setCorsHeaders(response);
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onUpdate: " ANSI_COLOR_BLUE "/update HttpMethod::OPTIONS Request, sent API_SUCCSSS" ANSI_COLOR_RESET);
		return;
	}
	if(request.method != HttpMethod::POST && request.method != HttpMethod::GET) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("not HTTP POST or GET"));
		return;
	}

	if(request.method == HttpMethod::POST) {
		if(app.ota.isProccessing()) {
			sendApiCode(response, API_CODES::API_UPDATE_IN_PROGRESS);
			return;
		}

		String romurl;
		{
			Jsonrpc::Root root(rpcCodec().db());
			auto update = root.update();
			if(!update) {
				sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
				return;
			}
			auto updateRequest = update.toUpdateRequest();
			if(!importConfigBody(request, response, updateRequest, F("could not parse HTTP body"))) {
				return;
			}
			romurl = updateRequest.rom.getUrl();
		}

		//String spiffsurl;
		//Json::getValue(doc[F("spiffs")][F("url")],spiffsurl);

		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onUpdate: " ANSI_COLOR_BLUE "starting update process with \n    romurl: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, romurl.c_str());
		if(romurl == "") {
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onUpdate: " ANSI_COLOR_BLUE "missing rom url" ANSI_COLOR_RESET);
			sendApiCode(response, API_CODES::API_MISSING_PARAM);
		} else {
			app.ota.start(romurl);
			setCorsHeaders(response);
			sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
		}
		return;
	}
	// Single int field: no ConfigDB schema/ArduinoJson needed, build it in place.
	String payload;
	payload += F("{\"status\":");
	payload += int(app.ota.getStatus());
	payload += '}';

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.setContentType(MIME_JSON);
	response.sendString(payload);

#endif
}

/**
 * @brief Handles the HTTP GET request for the ping endpoint.
 *
 * simple call-response to check if we can reach server
 *
 * This function is responsible for handling the HTTP GET request for the ping endpoint.
 * It checks if the request method is GET, and if not, it sends a bad request response.
 * If the request method is GET, it creates a JSON object with the key "ping" and value "pong",
 * and sends the JSON response using the sendApiResponse function.
 *
 * @param request The HTTP request object.
 * @param response The HTTP response object.
 */
void ApplicationWebserver::onPing(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::GET})) return;

	if(!checkHeap(response)) {
		return;
	}
	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.setContentType(MIME_JSON);
	response.sendString(F("{\"ping\":\"pong\"}"));
}

void ApplicationWebserver::onStop(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

    /*
	if(!checkHeap(response)) {
		return;
	}
	if(request.method != HttpMethod::POST) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("not HTTP POST"));
		return;
	}
    */

	String msg;
	const bool ok = dispatchBodyCommand(request, F("stop"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onSkip(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

	String msg;
	const bool ok = dispatchBodyCommand(request, F("skip"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onPause(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

	String msg;
	const bool ok = dispatchBodyCommand(request, F("pause"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onContinue(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

	String msg;
	const bool ok = dispatchBodyCommand(request, F("continue"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onBlink(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

	String msg;
	const bool ok = dispatchBodyCommand(request, F("blink"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onToggle(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::POST})) return;

	String msg;
	const bool ok = dispatchBodyCommand(request, F("toggle"), msg);

	if(ok) {
		sendApiCode(response, API_CODES::API_SUCCESS, (const char*)nullptr);
	} else {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, msg);
	}
}


void ApplicationWebserver::onHosts(HttpRequest& request, HttpResponse& response)
{
    if(!preflightRequest(request, response, {HttpMethod::GET})) return;

    if(!app.controllers) {
        setCorsHeaders(response);
		cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onHosts: " ANSI_COLOR_BLUE "Controllers not initialized" ANSI_COLOR_RESET);
		DynamicJsonDocument doc(256);
        return;
    }

    bool showAll = request.getQueryParameter(F("all")) == "1" || request.getQueryParameter(F("all")) == "true";
	bool showDebug= request.getQueryParameter(F("debug"))== "1" || request.getQueryParameter(F("debug")) == "true";

    Controllers::JsonFilter filter;
    if (showAll || showDebug) {
        filter = Controllers::ALL_ENTRIES;  // Show all controllers including incomplete ones
    } else {
        filter = Controllers::VISIBLE_ONLY; // Show only visible/online controllers
    }

    setCorsHeaders(response);
    response.setContentType(MIME_JSON);

    // Use the JsonStream for automatic streaming
    auto stream = app.controllers->createJsonStream(filter, false); // Compact format for HTTP
	if(!stream) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
		return;
	}
    response.sendDataStream(stream.release(), MIME_JSON);

//todo
}

void ApplicationWebserver::onData(HttpRequest& request, HttpResponse& response){
    if(!preflightRequest(request, response, {HttpMethod::POST, HttpMethod::GET}, 12000)) return;

	if(request.method==HttpMethod::GET){
		setCorsHeaders(response);

		response.setContentType(F("application/json"));

		auto dataStream = app.data->createExportStream(ConfigDB::Json::format);
		if(!dataStream) {
			sendApiCode(response, API_CODES::API_BAD_REQUEST, F("low memory"));
			return;
		}
		response.sendDataStream(dataStream.release(), MIME_JSON);

	} else if (request.method==HttpMethod::POST){

		auto bodyStream = request.getBodyStream();
		if(bodyStream) {
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onData: " ANSI_COLOR_BLUE "received Data bodyStream" ANSI_COLOR_RESET);
			ConfigDB::Status status = app.data->importFromStream(ConfigDB::Json::format, *bodyStream);
			String statusMsg = status.toString();
			if(status){
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onData: " ANSI_COLOR_BLUE "successfully updated app-data" ANSI_COLOR_RESET);
				sendApiCode(response, API_CODES::API_SUCCESS, statusMsg);
			}else{
				cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onData: " ANSI_COLOR_BLUE "could not update app-data" ANSI_COLOR_RESET);
				sendApiCode(response, API_CODES::API_BAD_REQUEST, statusMsg);
			}
		}else{
			cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onData: " ANSI_COLOR_BLUE "could not get bodyStream" ANSI_COLOR_RESET);
			sendApiCode(response, API_CODES::API_BAD_REQUEST, F("could not get bodyStream"));
		}
	}

	return;
}

/*
 * List the committed boot snapshots on the secondary LittleFS partition
 * (lfs1), newest first. Each entry records the firmware and ConfigDB schema
 * that produced it; `compatible` tells the client whether the current firmware
 * can consume it without an explicit force.
 */
void ApplicationWebserver::onConfigBackups(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::GET}, 9000)) {
		return;
	}

	std::vector<ConfigBackup::Entry> entries;
	const bool available = configBackup.list(entries);

	DynamicJsonDocument doc(3072);
	doc[F("success")] = available;
	if(!available) {
		doc[F("error")] = F("backup partition unavailable");
	}
	doc[F("firmware")] = fw_git_version;
	JsonArray backups = doc.createNestedArray(F("backups"));
	for(const auto& entry : entries) {
		JsonObject item = backups.createNestedObject();
		item[F("id")] = entry.id;
		item[F("firmware")] = entry.fw;
		item[F("apiVersion")] = entry.apiVersion;
		item[F("schemaHash")] = entry.schemaHash;
		item[F("created")] = entry.created;
		item[F("compatible")] = entry.compatible;
	}

	String payload;
	serializeJson(doc, payload);

	setCorsHeaders(response);
	response.setHeader(F("accept"), F("GET, POST, OPTIONS"));
	response.code = HTTP_STATUS_OK;
	response.setContentType(MIME_JSON);
	response.sendString(payload);
}

/*
 * Queue a snapshot for restore. The copy is applied early in the next boot,
 * before ConfigDB is opened, and a safety snapshot of the current state is
 * taken first. By default the device restarts shortly after acknowledging.
 */
void ApplicationWebserver::onConfigBackupRestore(HttpRequest& request, HttpResponse& response)
{
	if(!preflightRequest(request, response, {HttpMethod::POST}, 5000)) {
		return;
	}

	DynamicJsonDocument doc(512);
	auto bodyStream = request.getBodyStream();
	auto err = bodyStream ? deserializeJson(doc, *bodyStream) : deserializeJson(doc, request.getBody());
	if(err) {
		sendApiCode(response, API_CODES::API_BAD_REQUEST, F("invalid JSON body"));
		return;
	}

	const String id = doc[F("id")].as<String>();
	const bool force = doc[F("force")] | false;
	const bool reboot = doc[F("reboot")] | true;
	if(id.length() == 0) {
		sendApiCode(response, API_CODES::API_MISSING_PARAM, F("id"));
		return;
	}

	String error;
	if(!configBackup.requestRestore(id, force, error)) {
		cdebug_w(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfigBackupRestore: " ANSI_COLOR_YELLOW "restore of %s refused: %s" ANSI_COLOR_RESET,
				 id.c_str(), error.c_str());
		sendApiCode(response, API_CODES::API_BAD_REQUEST, error);
		return;
	}

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onConfigBackupRestore: " ANSI_COLOR_BLUE "restore of %s queued%s" ANSI_COLOR_RESET,
			 id.c_str(), force ? " (forced)" : "");
	sendApiCode(response, API_CODES::API_SUCCESS, F("restore queued; configuration is restored on next boot"));
	if(reboot) {
		app.delayedCMD(F("restart"), 2000);
	}
}

void ApplicationWebserver::onSetOn(HttpRequest &request, HttpResponse &response) {
    if(!preflightRequest(request, response, {HttpMethod::POST}, 4000)) return;


	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onSetOn: " ANSI_COLOR_BLUE "onSetOn" ANSI_COLOR_RESET);

	if(!app.api) {
		sendApiCode(response, API_BAD_REQUEST, F("api not initialized"));
		return;
	}

	String msg;
	if(dispatchBodyCommand(request, F("setOn"), msg)) {
		sendApiCode(response, API_SUCCESS, F("SetOn OK"));
	} else {
		sendApiCode(response, API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::onSetOff(HttpRequest &request, HttpResponse &response) {
    if(!preflightRequest(request, response, {HttpMethod::POST}, 4000)) return;

	cdebug_i(APPLICATIONWEBSERVER, "ApplicationWebserver::onSetOff: " ANSI_COLOR_BLUE "onSetOff" ANSI_COLOR_RESET);

	if(!app.api) {
		sendApiCode(response, API_BAD_REQUEST, F("api not initialized"));
		return;
	}

	String msg;
	if(dispatchBodyCommand(request, F("setOff"), msg)) {
		sendApiCode(response, API_SUCCESS, F("SetOff OK"));
	} else {
		sendApiCode(response, API_BAD_REQUEST, msg);
	}
}

void ApplicationWebserver::setCorsHeaders(HttpResponse& response)
{
	response.setAllowCrossDomainOrigin("*");
	response.setHeader(F("Access-Control-Allow-Headers"), F("Content-Type, Cache-Control, Authorization"));
	// Let browsers cache the preflight approval for a day. Without this every
	// single cross-origin API call pays an extra OPTIONS round-trip, doubling
	// TCP connection churn on the tiny lwIP PCB pool.
	response.setHeader(F("Access-Control-Max-Age"), F("86400"));
}
