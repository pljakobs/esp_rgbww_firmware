/**
 * @file
 * @author  Patrick Jahns http://github.com/patrickjahns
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
#include <CallbackTiming.h>
#include <Network/Mqtt/MqttBuffer.h>
#include <BufferInputStream.h>
#include <apihandler.h>

namespace {
// Pace for clearing legacy retained HA discovery topics after connect.
constexpr uint32_t HA_CLEANUP_INTERVAL_MS = 250;
} // namespace

AppMqttClient::AppMqttClient()
{
}

AppMqttClient::~AppMqttClient()
{
    stop();
	delete mqtt;
	mqtt = nullptr;
}

void AppMqttClient::onComplete(TcpClient& client, bool success)
//onComplete handler for mqtt
{
    if(!_running) {
        return;
    }
	// lost connection
		connectDelayed(2000);

	// Restart connection attempt after few seconds
}

void AppMqttClient::connectDelayed(int delay)
{
    if(!_running) {
        return;
    }
	cdebug_d(APPMQTTCLIENT, "AppMqttClient::connectDelayed: " "MQTT::connectDelayed");
	_procTimer.initializeMs(delay, TimerDelegate(&AppMqttClient::connect, this)).startOnce();
}

void AppMqttClient::connect()
{
    if(!_running) {
        return;
    }
	if(!mqtt ){
		cdebug_i(APPMQTTCLIENT, "AppMqttClient::connect: " ANSI_COLOR_BLUE "no mqtt client object" ANSI_COLOR_RESET);
		return;
	}
	if(mqtt->getConnectionState() == TcpClientState::eTCS_Connected ||
	   mqtt->getConnectionState() == TcpClientState::eTCS_Connecting)
	   {
		cdebug_i(APPMQTTCLIENT, "AppMqttClient::connect: " ANSI_COLOR_BLUE "mqtt already connecting" ANSI_COLOR_RESET);
		return;
	   }

	String availabilityTopic = buildTopic(F("availability"));
	if(!mqtt->setWill(availabilityTopic, F("offline"),
					  MqttClient::getFlags(MQTT_QOS_AT_LEAST_ONCE, MQTT_RETAIN_TRUE))) {
		debugf("Unable to set the last will and testament. Most probably there is not enough memory on the device.");
	}
	//    0);app.cfg.network.mqtt.username, app.cfg.network.mqtt.password);
	//debug_i(ANSI_COLOR_BLUE "MqttClient: Server: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " Port: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "\n" ANSI_COLOR_RESET, app.cfg.network.mqtt.server.c_str(), app.cfg.network.mqtt.port);
	Url url;
	{
		AppConfig::Network network(*app.cfg);
		url = F("mqtt://") + network.mqtt.getUsername() + F(":") + network.mqtt.getPassword() + F("@") +
				  network.mqtt.getServer() + F(":") + String(network.mqtt.getPort());
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::connect: " ANSI_COLOR_BLUE "mqtt url: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE ", id: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, url.toString().c_str(), _id.c_str());

	} // end ConfigDB network context
#ifdef ENABLE_SSL
	// not need i guess? mqtt->addSslOptions(SSL_SERVER_VERIFY_LATER);

#include <ssl/private_key.h>
#include <ssl/cert.h>

	mqtt->setSslKeyCert(default_private_key, default_private_key_len, default_certificate, default_certificate_len,
						NULL, true);

#endif
	// Assign a disconnect callback function
	mqtt->setCompleteDelegate(TcpClientCompleteDelegate(&AppMqttClient::onComplete, this));

	mqtt->connect(url, _id);
}

// ToDo: rework this so the class is less depending on the app itself but rather the app initializes the calls
void AppMqttClient::init()
{
	cdebug_i(APPMQTTCLIENT, "AppMqttClient::init: " ANSI_COLOR_BLUE "mqtt - init" ANSI_COLOR_RESET);
	AppConfig::General general(*app.cfg);
	if(general.getDeviceName().length() > 0) {
		cdebug_w(APPMQTTCLIENT, "AppMqttClient::init: " ANSI_COLOR_YELLOW "building MQTT ID from device name: '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW "'\n" ANSI_COLOR_RESET, general.getDeviceName().c_str());
		_id = general.getDeviceName();
	} else {
		cdebug_w(APPMQTTCLIENT, "AppMqttClient::init: " ANSI_COLOR_YELLOW "building MQTT ID from chip id (device name is: '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW "')\n" ANSI_COLOR_RESET,
				general.getDeviceName().c_str());
		_id = String("rgbww_") + String(system_get_chip_id());
		cdebug_i(APPMQTTCLIENT, "AppMqttClient::init: " ANSI_COLOR_BLUE "ID: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "\n" ANSI_COLOR_RESET, _id.c_str());
	}

	cdebug_i(APPMQTTCLIENT, "AppMqttClient::init: " ANSI_COLOR_BLUE "finished mqtt init\n" ANSI_COLOR_RESET);
}

void AppMqttClient::start()
{
	cdebug_i(APPMQTTCLIENT, "AppMqttClient::start: " ANSI_COLOR_BLUE "Start MQTT" ANSI_COLOR_RESET);

    _running = true;
	init();
    if(mqtt) {
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::start: " ANSI_COLOR_BLUE "mqttclient start - reusing existing mqtt client" ANSI_COLOR_RESET);
        connect();
        return;
	}
	mqtt = new MqttClient();
	if(!mqtt) {
		cdebug_e(APPMQTTCLIENT, "AppMqttClient::start: " ANSI_COLOR_RED "mqttclient start - MqttClient allocation failed" ANSI_COLOR_RESET);
		return;
	}
	mqtt->setEventHandler(MQTT_TYPE_PUBLISH, MqttDelegate(&AppMqttClient::onMessageReceived, this));
	mqtt->setConnectedHandler(MqttDelegate(&AppMqttClient::onConnected,this));
	connect();
}

int AppMqttClient::onConnected(MqttClient& client, mqtt_message_t* message){
	cdebug_i(APPMQTTCLIENT, "AppMqttClient::onConnected: " ANSI_COLOR_BLUE "MQTT Broker connected!!" ANSI_COLOR_RESET);
    _hasLastColor = false;
	// Publish availability "online" to match the LWT "offline"
	publish(buildTopic(F("availability")), F("online"), true);
	clearRetainedHaDiscovery();
#if HAS_INA219_EXTENSION
	if(app.ina219) app.webserver.publishIna219(false);
#endif
	{
		AppConfig::Sync sync(*app.cfg);
		if(sync.getClockSlaveEnabled()) {
			mqtt->subscribe(sync.getClockSlaveTopic());
		}
		if(sync.getCmdSlaveEnabled()) {
			mqtt->subscribe(sync.getCmdSlaveTopic());
		}
		if(sync.getColorSlaveEnabled()) {
			cdebug_d(APPMQTTCLIENT, "AppMqttClient::onConnected: " "Subscribe: %s\n", sync.getColorSlaveTopic().c_str());
			mqtt->subscribe(sync.getColorSlaveTopic());
		}
	}
	return 0;
}

void AppMqttClient::stop()
{
    _running = false;
    _procTimer.stop();
    _haCleanupTimer.stop();
    if(!mqtt) {
        return;
    }
    // Do not delete the client while async DNS/TCP callbacks may still be in flight.
    mqtt->setCompleteDelegate(TcpClientCompleteDelegate());
    mqtt->setEventHandler(MQTT_TYPE_PUBLISH, MqttDelegate());
    mqtt->setConnectedHandler(MqttDelegate());
}

bool AppMqttClient::isRunning() const
{
	return (mqtt != nullptr);
}

int AppMqttClient::onMessageReceived(MqttClient& client, mqtt_message_t* msg)
{
	CALLBACK_TIMING_SCOPE(timing, MqttReceive);
	String topic = MqttBuffer(msg->publish.topic_name);

    String message = MqttBuffer(msg->publish.content);

    cdebug_i(APPMQTTCLIENT, "AppMqttClient::onMessageReceived: " ANSI_COLOR_BLUE "MQTT: Received message on topic: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, topic.c_str());
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::onMessageReceived: " ANSI_COLOR_BLUE "MQTT: Message content: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, message.c_str());

	AppConfig::Sync sync(*app.cfg);
	if(sync.getClockSlaveEnabled() && (topic == sync.getClockSlaveTopic())) {
		if(message == F("reset")) {
			app.rgbwwctrl.onMasterClockReset();
		} else {
			uint32_t clock = message.toInt();
			app.rgbwwctrl.onMasterClock(clock);
		}
    } else if((sync.getCmdSlaveEnabled() && topic == sync.getCmdSlaveTopic()) ||
              (sync.getColorSlaveEnabled() && topic == sync.getColorSlaveTopic())) {
        if(!app.api) {
            cdebug_w(APPMQTTCLIENT, "AppMqttClient::onMessageReceived: " ANSI_COLOR_YELLOW "MQTT sync command ignored: api not initialized" ANSI_COLOR_RESET);
            return 0;
        }

        if(topic == sync.getCmdSlaveTopic()) {
            String error;
            if(!app.api->dispatchJsonRpc(message, error, false)) {
                cdebug_w(APPMQTTCLIENT, "AppMqttClient::onMessageReceived: " ANSI_COLOR_YELLOW "MQTT cmd failed: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW "" ANSI_COLOR_RESET, error.c_str());
            }
        } else {
            String error;
            BufferInputStream input(message);
			if(!app.api->dispatchCommandFromStream(F("color"), input, error, false)) {
                cdebug_w(APPMQTTCLIENT, "AppMqttClient::onMessageReceived: " ANSI_COLOR_YELLOW "MQTT color failed: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_YELLOW "" ANSI_COLOR_RESET, error.c_str());
            }
        }
	}
	return 0;
}

// Firmware builds that still contained the (now removed, parked in
// deprecated/HA-mqtt) Home Assistant MQTT integration published retained
// discovery config and state messages with the integration enabled by
// default. Those retained messages keep stale Home Assistant entities alive
// even after the integration was removed, so clear them once per boot.
//
// The deletions are staggered on a timer so the burst cannot fill the MQTT
// send queue (which would also reject the sync subscriptions issued during
// onConnected), and a topic only counts as done once the client accepted the
// message. On rejection the same topic is retried on the next tick; after a
// disconnect the whole (idempotent) sequence restarts on reconnect, since
// QoS0 messages queued on the old connection may never have been sent.
void AppMqttClient::clearRetainedHaDiscovery()
{
	if(_haCleanupDone) {
		return;
	}
	_haCleanupIndex = 0;
	_haCleanupTimer.initializeMs(HA_CLEANUP_INTERVAL_MS, TimerDelegate(&AppMqttClient::sendNextHaCleanup, this))
		.start();
}

void AppMqttClient::sendNextHaCleanup()
{
	if(_haCleanupDone) {
		_haCleanupTimer.stop();
		return;
	}
	if(!mqtt || mqtt->getConnectionState() != TcpClientState::eTCS_Connected) {
		// Connection gone; onConnected() re-arms the timer after reconnect.
		_haCleanupTimer.stop();
		return;
	}

	// Reconstruct the old topic layout: <prefix>/light/<node_id>/<object>/...
	// The old default discovery prefix was "homeassistant" and the default
	// node id fell back to the MQTT client id with spaces replaced.
	static const char* const objects[] = {"1", "red", "green", "blue", "warm_white", "cool_white"};
	constexpr uint8_t topicCount = 2 * (sizeof(objects) / sizeof(objects[0]));

	String nodeId = _id;
	nodeId.trim();
	nodeId.replace(F(" "), F("_"));
	String topic = F("homeassistant/light/") + nodeId + '/' + objects[_haCleanupIndex / 2] +
				   ((_haCleanupIndex % 2) ? F("/state") : F("/config"));

	// Publishing a zero-length retained payload deletes the retained message.
	// Only advance once the client accepted it; a full send queue returns
	// false and the same topic is retried on the next tick.
	if(mqtt->publish(topic, String::empty, MqttClient::getFlags(MQTT_QOS_AT_MOST_ONCE, MQTT_RETAIN_TRUE))) {
		++_haCleanupIndex;
	} else {
		cdebug_w(APPMQTTCLIENT, "AppMqttClient::sendNextHaCleanup: " ANSI_COLOR_YELLOW "publish rejected, retrying %s" ANSI_COLOR_RESET, topic.c_str());
	}

	if(_haCleanupIndex >= topicCount) {
		_haCleanupDone = true;
		_haCleanupTimer.stop();
		cdebug_i(APPMQTTCLIENT, "AppMqttClient::sendNextHaCleanup: " ANSI_COLOR_BLUE "cleared all retained HA discovery topics" ANSI_COLOR_RESET);
	}
}

void AppMqttClient::publish(const String& topic, const String& data, bool retain)
{

	if(!mqtt) {
		cdebug_w(APPMQTTCLIENT, "AppMqttClient::publish: " ANSI_COLOR_YELLOW "no MQTT object\n" ANSI_COLOR_RESET);
		return;
	}

	TcpClientState state = mqtt->getConnectionState();
	if(state == TcpClientState::eTCS_Connected) {
		mqtt->publish(topic, data, retain);
	} else {
		cdebug_w(APPMQTTCLIENT, "AppMqttClient::publish: " ANSI_COLOR_YELLOW "not connected.\n" ANSI_COLOR_RESET);
	}
}

void AppMqttClient::publishCurrentRaw(const RGBWWLed& light, uint16_t index)
{
    const ChannelOutput raw = light.getCurrentOutput();
    if(_hasLastColor && !_lastColorWasHsv && _lastColorLight == index && raw == _lastRaw)
		return;
	_lastRaw = raw;
    _lastColorLight = index;
    _hasLastColor = true;
    _lastColorWasHsv = false;

	cdebug_d(APPMQTTCLIENT, "AppMqttClient::publishCurrentRaw: " "ApplicationMQTTClient::publishCurrentRaw\n");

	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	if(auto update = root.update()) {
        auto command = update.toCommandRequestFields();
		command.setCmd(F("solid"));
		command.setT(0);
        if(light.usesNamedRawChannels()) {
            auto named = command.raw.toRawInputNamed();
            named.setR(String(raw.r));
            named.setG(String(raw.g));
            named.setB(String(raw.b));
            named.setCw(String(raw.cw));
            named.setWw(String(raw.ww));
        } else {
            auto indexed = command.raw.toRawInputIndexed();
            RGBWWLed::ChannelList channels;
            light.getChannels(channels);
            for(auto channel : channels) {
                switch(channel) {
                case CtrlChannel::Red: indexed.addItem(String(raw.r)); break;
                case CtrlChannel::Green: indexed.addItem(String(raw.g)); break;
                case CtrlChannel::Blue: indexed.addItem(String(raw.b)); break;
                case CtrlChannel::WarmWhite: indexed.addItem(String(raw.ww)); break;
                case CtrlChannel::ColdWhite: indexed.addItem(String(raw.cw)); break;
                default: break;
                }
            }
        }
	}
	String jsonMsg;
    if(codec.renderPayload(root.asCommandRequestFields(), jsonMsg) && normalizeRawUnionForWire(jsonMsg)) {
		publish(buildTopic(F("color")), jsonMsg, true);
	}
}

void AppMqttClient::publishCurrentHsv(const RGBWWLed& light, uint16_t index)
{
    const HSVCT color = light.getCurrentColor();
    if(_hasLastColor && _lastColorWasHsv && _lastColorLight == index && color == _lastHsv)
		return;
	_lastHsv = color;
    _lastColorLight = index;
    _hasLastColor = true;
    _lastColorWasHsv = true;

	cdebug_d(APPMQTTCLIENT, "AppMqttClient::publishCurrentHsv: " "ApplicationMQTTClient::publishCurrentHsv\n");

	float h, s, v;
	int ct;
	color.asRadian(h, s, v, ct);

	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	if(auto update = root.update()) {
		auto command = update.toCommandFields();
		command.setCmd(F("solid"));
		command.setT(0);
		command.hsv.setH(h);
		command.hsv.setS(s);
		command.hsv.setV(v);
		command.hsv.setCt(ct);
	}
	String jsonMsg;
	if(codec.renderPayload(root.asCommandFields(), jsonMsg)) {
		publish(buildTopic(F("color")), jsonMsg, true);
	}
}

String AppMqttClient::buildTopic(const String& suffix)
{
	AppConfig::Network network(*app.cfg);
	String topic = network.mqtt.getTopicBase();
	topic += _id + F("/");
	return topic + suffix;
}

#if HAS_INA219_EXTENSION
void AppMqttClient::publishIna219(const String& payload)
{
	if(!_running || !mqtt || mqtt->getConnectionState() != TcpClientState::eTCS_Connected) return;
	if(!mqtt->publish(buildTopic(F("extensions/current-1/readings")), payload, 0)) {
		cdebug_w(APPMQTTCLIENT, "INA219: failed to publish reading");
	}
}
#endif

void AppMqttClient::publishClock(uint32_t steps)
{
	if(_firstClock) {
		this->publishClockReset();
		_firstClock = false;
	} else {
		String msg;
		msg += steps;

		publish(buildTopic(F("clock")), msg, false);
	}
}

void AppMqttClient::publishClockReset()
{
	publish(buildTopic(F("clock")), F("reset"), false);
}

void AppMqttClient::publishClockInterval(uint32_t curInterval)
{
	String msg;
	msg += curInterval;

	publish(buildTopic(F("clock_interval")), msg, false);
}

void AppMqttClient::publishClockSlaveOffset(int offset)
{
	String msg;
	msg += offset;

	publish(buildTopic(F("clock_slave_offset")), msg, false);
}

void AppMqttClient::publishCommand(const String& method, const JsonObject& params)
{
	cdebug_d(APPMQTTCLIENT, "AppMqttClient::publishCommand: " "%s\n", method.c_str());

	String msgStr;
	if(method == F("wifi_status") || method == F("transition_finished") || method == F("clock_slave_status") ||
	   method == F("keep_alive") || method == F("color_event")) {
		auto& codec = rpcCodec();
		Jsonrpc::Root root(codec.db());
		if(auto update = root.update()) {
			if(method == F("transition_finished")) {
				auto finished = update.toTransitionFinished();
				finished.setName(params[F("name")] | "");
				finished.setRequeued(params[F("requeued")] | false);
			} else if(method == F("clock_slave_status")) {
				auto status = update.toClockSlaveStatus();
				status.setOffset(params[F("offset")] | 0);
				status.setCurrentInterval(params[F("current_interval")] | 0);
			} else if(method == F("keep_alive")) {
				update.toKeepAlive();
			} else if(method == F("color_event")) {
				auto color = update.toColor();
				if(params.containsKey(F("raw"))) {
                    auto raw = color.toRaw();
                    JsonVariant rawValue = params[F("raw")];
                    if(rawValue.is<JsonArray>()) {
                        auto indexed = raw.toRawIndexed();
                        for(JsonVariant value : rawValue.as<JsonArray>()) {
                            indexed.addItem(value | 0);
                        }
                    } else {
                        auto named = raw.toRawNamed();
                        auto p = rawValue.as<JsonObject>();
                        named.setR(p[F("r")] | 0);
                        named.setG(p[F("g")] | 0);
                        named.setB(p[F("b")] | 0);
                        named.setWw(p[F("ww")] | 0);
                        named.setCw(p[F("cw")] | 0);
                    }
				} else if(params.containsKey(F("hsv"))) {
					auto hsv = color.toHsv();
					auto p = params[F("hsv")].as<JsonObject>();
					hsv.setH(p[F("h")] | 0.0f);
					hsv.setS(p[F("s")] | 0.0f);
					hsv.setV(p[F("v")] | 0.0f);
					hsv.setCt(p[F("ct")] | 0);
				}
			}
		}
		if(method == F("wifi_status")) {
			if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asWifiStatus(), msgStr)) {
				publish(buildTopic(F("command")), msgStr, false);
				return;
			}
		} else if(method == F("transition_finished")) {
			if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asTransitionFinished(), msgStr)) {
				publish(buildTopic(F("command")), msgStr, false);
				return;
			}
		} else if(method == F("clock_slave_status")) {
			if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asClockSlaveStatus(), msgStr)) {
				publish(buildTopic(F("command")), msgStr, false);
				return;
			}
		} else if(method == F("keep_alive")) {
			if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asKeepAlive(), msgStr)) {
				publish(buildTopic(F("command")), msgStr, false);
				return;
			}
		} else if(method == F("color_event")) {
            if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asColor(), msgStr) &&
               normalizeRawUnionForWire(msgStr)) {
				publish(buildTopic(F("command")), msgStr, false);
				return;
			}
		}
	}

    auto& codec = rpcCodec();
    Jsonrpc::Root root(codec.db());
    if(auto update = root.update()) {
        auto command = update.toCommandFields();
        command.setCmd(method);
        command.setT(params[F("t")] | 0);
        command.setS(params[F("s")] | 0);
        command.setR(params[F("r")] | false);
        command.setD(params[F("d")] | 0);
        command.setName(params[F("name")] | "");
        command.setQ(params[F("q")] | "");
        if(params.containsKey(F("raw"))) {
            auto raw = command.raw;
            auto value = params[F("raw")].as<JsonObject>();
            raw.setR(value[F("r")] | 0);
            raw.setG(value[F("g")] | 0);
            raw.setB(value[F("b")] | 0);
            raw.setWw(value[F("ww")] | 0);
            raw.setCw(value[F("cw")] | 0);
        }
        if(params.containsKey(F("hsv"))) {
            auto hsv = command.hsv;
            auto value = params[F("hsv")].as<JsonObject>();
            hsv.setH(value[F("h")] | 0.0f);
            hsv.setS(value[F("s")] | 0.0f);
            hsv.setV(value[F("v")] | 0.0f);
            hsv.setCt(value[F("ct")] | 0);
        }
    }
    if(codec.render({0, JsonRPC::Message::Kind::notification, method}, root.asCommandFields(), msgStr)) {
        publish(buildTopic(F("command")), msgStr, false);
    }
}

void AppMqttClient::publishCommandJson(const String& rpcMessage)
{
    publish(buildTopic(F("command")), rpcMessage, false);
}

void AppMqttClient::publishTransitionFinished(const String& name, bool requeued)
{
	cdebug_d(APPMQTTCLIENT, "AppMqttClient::publishTransitionFinished: " "%s\n", name.c_str());

	auto& codec = rpcCodec();
	Jsonrpc::Root root(codec.db());
	if(auto update = root.update()) {
		auto finished = update.toTransitionFinished();
		finished.setName(name);
		finished.setRequeued(requeued);
	}

	String jsonMsg;
	if(codec.renderPayload(root.asTransitionFinished(), jsonMsg)) {
		publish(buildTopic(F("transition_finished")), jsonMsg, true);
	}
}
