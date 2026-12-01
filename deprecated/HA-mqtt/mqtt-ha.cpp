/*
 * PARKED CODE — Home Assistant MQTT discovery support (incomplete, untested)
 *
 * Extracted from app/mqtt.cpp when the HA-MQTT integration was removed from
 * the main project. See deprecated/HA-mqtt/README.md for the full context and
 * the list of hook points that were removed from the live code.
 *
 * ===== Hook points removed from app/mqtt.cpp =====
 *
 * AppMqttClient::onConnected():
 *     // Reset discovery flag so config is re-published after a broker restart.
 *     _haConfigPublished = false;
 *     ...
 *     {
 *         AppConfig::Network network(*app.cfg);
 *         if(network.mqtt.homeassistant.getEnable()){
 *             initHomeAssistant();
 *         }else{
 *             cdebug_i(APPMQTTCLIENT, "AppMqttClient::onConnected: home assistant compatibility disabled");
 *         }
 *     }
 *
 * AppMqttClient::onMessageReceived() — before sync-topic handling:
 *     // Check if this is a Home Assistant command
 *     if (_haEnabled) {
 *         String haCommandTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/set");
 *         if (topic == haCommandTopic) {
 *             handleHomeAssistantCommand(message);
 *             return 0;
 *         }
 *         Vector<String> activeChannels;
 *         getActiveChannelNames(activeChannels);
 *         for (unsigned i = 0; i < activeChannels.count(); i++) {
 *             String channelCommandTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + activeChannels[i] + F("/set");
 *             if (topic == channelCommandTopic) {
 *                 handleChannelCommand(activeChannels[i], message);
 *                 return 0;
 *             }
 *         }
 *     }
 *
 * AppMqttClient::publishCurrentRaw() — after publishing the color topic:
 *     if (_haEnabled) {
 *         publishHAState(raw, nullptr);
 *     }
 *
 * AppMqttClient::publishCurrentHsv() — after publishing the color topic:
 *     if (_haEnabled) {
 *         publishHAState(light.getCurrentOutput(), &color);
 *     }
 *
 * ===== Extracted function bodies follow =====
 */

void AppMqttClient::initHomeAssistant() {
    {
        AppConfig::Network network(*app.cfg);
        _haEnabled = network.mqtt.homeassistant.getEnable();
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "intialize Home Assistant topics" ANSI_COLOR_RESET);
        if (!_haEnabled) {
            return;
        }

        _haDiscoveryPrefix = network.mqtt.homeassistant.getDiscoveryPrefix();
        _haNodeId = network.mqtt.homeassistant.getNodeId();
    }
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "HA::discoveryPrefix: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET,_haDiscoveryPrefix.c_str());
	cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "HA::NodeId: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, _haNodeId.c_str());
    
    // If node_id is empty, use the device ID (controller name)
    if (_haNodeId.length() == 0) {
        _haNodeId = _id;  // This is the controller name
    }
    
    // Clean up node ID: trim spaces and replace spaces with underscores for MQTT topic compatibility
    _haNodeId.trim();
    _haNodeId.replace(F(" "), ("_"));
    
    // Generate unique_id from chip ID
    _haUniqueId = F("rgbww_") + String(system_get_chip_id());
    
    // Object ID for this light entity
    _haObjectId = "1";
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "HA::NodeId (device): " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, _haNodeId.c_str());
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "HA::UniqueId (chip): " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, _haUniqueId.c_str());
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "HA::ObjectId (entity): " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, _haObjectId.c_str());
    
    // Subscribe to the HA command topic
    if (mqtt && mqtt->getConnectionState() == TcpClientState::eTCS_Connected) {
        String commandTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/set");
        mqtt->subscribe(commandTopic);
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::initHomeAssistant: " ANSI_COLOR_BLUE "Subscribed to HA command topic: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, commandTopic.c_str());
    }
    
    // Publish the discovery configuration
    publishHomeAssistantConfig();
}

void AppMqttClient::publishHomeAssistantConfig() {
    if (!_haEnabled || _haConfigPublished) {
        return;
    }

    String deviceName;
    {
        AppConfig::General general(*app.cfg);
        deviceName = general.getDeviceName();
    }

    // Clean device name for use in MQTT topics (trim spaces and replace with underscores)
    String cleanDeviceName = deviceName;
    cleanDeviceName.trim();
    cleanDeviceName.replace(F(" "), F("_"));
    
    // Update node_id with clean name if it was auto-generated
    if (_haNodeId == deviceName || _haNodeId.indexOf(' ') >= 0) {
        _haNodeId = cleanDeviceName;
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHomeAssistantConfig: " ANSI_COLOR_BLUE "Updated HA node_id to clean version: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, _haNodeId.c_str());
    }
    
    auto& codec = rpcCodec();
    Jsonrpc::Root root(codec.db());
    auto update = root.update();
    if(!update) return;
    auto discovery = update.toHaDiscoveryMain();
    discovery.setName(deviceName);
    discovery.setUniqueId(_haUniqueId);
    discovery.setAvailabilityTopic(buildTopic(F("availability")));
    discovery.setPayloadAvailable(F("online"));
    discovery.setPayloadNotAvailable(F("offline"));
    discovery.setStateTopic(_haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/state"));
    discovery.setCommandTopic(_haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/set"));
    discovery.setSchema(F("json"));
    discovery.setBrightness(true);
    discovery.setBrightnessScale(100);
    discovery.setColorMode(true);

    Vector<String> supportedModes;
    getSupportedColorModes(supportedModes);
    for (unsigned i = 0; i < supportedModes.count(); i++) {
        discovery.supportedColorModes.addItem(supportedModes[i]);
    }
    
    // Add white temperature support for modes with warm white
    int colorMode = getCurrentColorMode();
    if (colorMode == 1 || colorMode == 3) { // RGBWW or RGBWWCW
        discovery.setMinMireds(153);
        discovery.setMaxMireds(370);
    }
    
    // Optimization
    discovery.setOptimistic(false);
    discovery.setRetain(true);
    discovery.device.identifiers.addItem(_haUniqueId);
    discovery.device.setName(deviceName);
    discovery.device.setModel(F("RGBWW Controller"));
    discovery.device.setManufacturer(F("ESP RGBWW Firmware"));
    discovery.device.setSwVersion(GITVERSION);
    
    // Publish discovery message
    String configTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/config");
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHomeAssistantConfig: " ANSI_COLOR_BLUE "Publishing HA config to topic: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, configTopic.c_str());
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHomeAssistantConfig: " ANSI_COLOR_BLUE "Device name: '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "', Node ID: '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "', Unique ID: '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "'" ANSI_COLOR_RESET, deviceName.c_str(), _haNodeId.c_str(), _haUniqueId.c_str());
    
    String configPayload;
    if(codec.renderPayload(root.asHaDiscoveryMain(), configPayload)) {
        publish(configTopic, configPayload, true);
    }
    
    _haConfigPublished = true;
    
    // Publish individual channel configurations
    Vector<String> activeChannels;
    getActiveChannelNames(activeChannels);
    for (unsigned i = 0; i < activeChannels.count(); i++) {
        publishChannelConfig(activeChannels[i]);
    }
    
    // Publish initial state
    publishHAState(app.rgbwwctrl.getCurrentOutput(), &app.rgbwwctrl.getCurrentColor());
}

void AppMqttClient::publishChannelConfig(const String& channelName) {
    if (!_haEnabled || !mqtt) return;

    String deviceName;
    {
        AppConfig::General general(*app.cfg);
        deviceName = general.getDeviceName();
    }

    // Topic: homeassistant/light/node_id/channel_name/config
    String configTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + channelName + F("/config");
    
    auto& codec = rpcCodec();
    Jsonrpc::Root root(codec.db());
    auto update = root.update();
    if(!update) return;
    auto discovery = update.toHaDiscoveryChannel();
    discovery.setName(deviceName + F(" ") + channelName);
    discovery.setUniqueId(_haUniqueId + F("_") + channelName);
    discovery.setStateTopic(_haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + channelName + F("/state"));
    discovery.setCommandTopic(_haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + channelName + F("/set"));
    discovery.setSchema(F("json"));
    discovery.setBrightness(true);
    discovery.setBrightnessScale(1023);
    discovery.setColorMode(false);
    discovery.device.identifiers.addItem(_haUniqueId);
    discovery.device.setName(deviceName);
    discovery.device.setModel(F("RGBWW Controller"));
    discovery.device.setManufacturer(F("ESP RGBWW Firmware"));
    discovery.device.setSwVersion(GITVERSION);
    
    // Subscribe to channel command topic
    if (mqtt && mqtt->getConnectionState() == TcpClientState::eTCS_Connected) {
        String commandTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + channelName + F("/set");
        mqtt->subscribe(commandTopic);
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishChannelConfig: " ANSI_COLOR_BLUE "Subscribed to channel command topic: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, commandTopic.c_str());
    }
    
    // Publish channel discovery message
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishChannelConfig: " ANSI_COLOR_BLUE "Publishing channel config for " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE " to: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, channelName.c_str(), configTopic.c_str());
    String configPayload;
    if(codec.renderPayload(root.asHaDiscoveryChannel(), configPayload)) {
        publish(configTopic, configPayload, true);
    }
}

void AppMqttClient::publishHAState(const ChannelOutput& raw, const HSVCT* pHsv) {
    if (!_haEnabled) {
        return;
    }
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHAState: " ANSI_COLOR_BLUE "HA: Publishing main light state" ANSI_COLOR_RESET);
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHAState: " ANSI_COLOR_BLUE "HA: Raw values - R:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " G:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " B:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " WW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " CW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, raw.r, raw.g, raw.b, raw.ww, raw.cw);
    
    // Get HSV values
    HSVCT color = pHsv ? *pHsv : app.rgbwwctrl.getCurrentColor();
    float h, s, v;
    int ct;
    color.asRadian(h, s, v, ct);
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHAState: " ANSI_COLOR_BLUE "HA: HSV values - H:" ANSI_COLOR_CYAN "%.3f" ANSI_COLOR_BLUE " deg, S:" ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "" ANSI_COLOR_CYAN "%%" ANSI_COLOR_BLUE ", V:" ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "" ANSI_COLOR_CYAN "%%" ANSI_COLOR_BLUE ", CT:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, h, s, v, ct);
    
    // asRadian() actually returns H in degrees (0-360°) and S,V in percentages (0-100%)
    float hue_degrees = h;      // Already in degrees
    float sat_percent = s;      // Already in percent  
    float val_percent = v;      // Already in percent
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHAState: " ANSI_COLOR_BLUE "HA: Converted for HA - H:" ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "°, S:" ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "" ANSI_COLOR_CYAN "%%" ANSI_COLOR_BLUE ", V:" ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "" ANSI_COLOR_CYAN "%%" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, hue_degrees, sat_percent, val_percent);
    
    const char* stateStr = v > 0 ? "ON" : "OFF";
    const uint8_t brightness = (uint8_t)val_percent;

    // Report the correct color_mode: "color_temp" when CT is active on a white-capable
    // device, otherwise "hs". Sending the wrong mode violates the HA MQTT JSON light
    // contract and causes HA to ignore the state update.
    int colorMode = getCurrentColorMode();
    bool supportsCT = (colorMode == 1 || colorMode == 3); // RGBWW or RGBWWCW

    auto& codec = rpcCodec();
    Jsonrpc::Root root(codec.db());
    String statePayload;
    bool rendered = false;
    if (supportsCT && ct > 0) {
        // Convert firmware CT (0–100) back to mireds for HA
        int mireds = 153 + ct * 217 / 100;
        if(auto update = root.update()) {
            auto state = update.toHaStateColorTemp();
            state.setState(stateStr);
            state.setBrightness(brightness);
            state.setColorMode(F("color_temp"));
            state.setColorTemp(v > 0 ? mireds : 0);
        }
        rendered = codec.renderPayload(root.asHaStateColorTemp(), statePayload);
    } else {
        if(auto update = root.update()) {
            auto state = update.toHaStateHs();
            state.setState(stateStr);
            state.setBrightness(brightness);
            state.setColorMode(F("hs"));
            state.color.setH(hue_degrees);
            state.color.setS(sat_percent);
        }
        rendered = codec.renderPayload(root.asHaStateHs(), statePayload);
    }
    
    String stateTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + _haObjectId + F("/state");
    if(rendered) {
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishHAState: " ANSI_COLOR_BLUE "HA: Publishing to topic '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "': " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, stateTopic.c_str(), statePayload.c_str());
        publish(stateTopic, statePayload, true);
    }
    
    // Publish individual channel states
    Vector<String> activeChannels;
    getActiveChannelNames(activeChannels);
    for (unsigned i = 0; i < activeChannels.count(); i++) {
        publishChannelState(activeChannels[i], raw);
    }
}

void AppMqttClient::publishChannelState(const String& channelName, const ChannelOutput& raw) {
    if (!_haEnabled) {
        return;
    }
    
    int channelValue = 0;
    
    // Map channel name to raw channel value (0-1023)
    // Check both configured names and standard fallback names
    if (channelName == F("red")) {
        channelValue = raw.r;
    } else if (channelName == F("green")) {
        channelValue = raw.g;
    } else if (channelName == F("blue")) {
        channelValue = raw.b;
    } else if (channelName == F("warmwhite") || channelName == F("warm_white")) {
        channelValue = raw.ww;
    } else if (channelName == F("coldwhite") || channelName == F("cool_white") || channelName == F("cold_white")) {
        channelValue = raw.cw;
    }
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishChannelState: " ANSI_COLOR_BLUE "HA: Publishing channel '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "' state: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " (0-1023 scale)" ANSI_COLOR_RESET, channelName.c_str(), channelValue);
    
    auto& codec = rpcCodec();
    Jsonrpc::Root root(codec.db());
    if(auto update = root.update()) {
        auto state = update.toHaChannelState();
        state.setState(channelValue > 0 ? "ON" : "OFF");
        state.setBrightness(channelValue);
    }
    String statePayload;
    if(!codec.renderPayload(root.asHaChannelState(), statePayload)) {
        return;
    }
    
    String stateTopic = _haDiscoveryPrefix + F("/light/") + _haNodeId + F("/") + channelName + F("/state");
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::publishChannelState: " ANSI_COLOR_BLUE "HA: Publishing to topic '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "': " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, stateTopic.c_str(), statePayload.c_str());
    publish(stateTopic, statePayload, true);
}

void AppMqttClient::handleChannelCommand(const String& channelName, const String& message) {
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Processing channel command for '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "': " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, channelName.c_str(), message.c_str());
    
    String state;
    String brightnessValue;
    {
        Jsonrpc::Root requestRoot(rpcCodec().db());
        auto requestUpdate = requestRoot.update();
        if(!requestUpdate) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_RED "HA: Could not allocate ConfigDB request" ANSI_COLOR_RESET);
            return;
        }
        auto command = requestUpdate.toHaChannelCommand();
        BufferInputStream input(message);
        const auto status = command.importFromStream(ConfigDB::Json::format, input);
        if(!status && !(status.error == ConfigDB::Error::FormatError &&
                        status.code.formatError == ConfigDB::FormatError::NotInSchema)) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_RED "HA: Failed to parse channel command JSON: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED "" ANSI_COLOR_RESET, status.toString().c_str());
            return;
        }
        state = command.getState();
        brightnessValue = command.getBrightness();
    }
    
    // Get current raw values
    ChannelOutput currentRaw = app.rgbwwctrl.getCurrentOutput();
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Current raw values - R:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " G:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " B:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " WW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " CW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, 
            currentRaw.r, currentRaw.g, currentRaw.b, currentRaw.ww, currentRaw.cw);
    
    // Handle state command
    if (state.length() > 0) {
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Channel state command: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, state.c_str());
        if (state == F("OFF")) {
            // Turn off this channel
            if (channelName == F("red")) {
                currentRaw.r = 0;
                cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting red channel to 0" ANSI_COLOR_RESET);
            } else if (channelName == F("green")) {
                currentRaw.g = 0;
                cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting green channel to 0" ANSI_COLOR_RESET);
            } else if (channelName == F("blue")) {
                currentRaw.b = 0;
                cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting blue channel to 0" ANSI_COLOR_RESET);
            } else if (channelName == F("warmwhite") || channelName == F("warm_white")) {
                currentRaw.ww = 0;
                cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting warm white channel to 0" ANSI_COLOR_RESET);
            } else if (channelName == F("coldwhite") || channelName == F("cool_white")) {
                currentRaw.cw = 0;
                cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting cool white channel to 0" ANSI_COLOR_RESET);
            }
        }
    }
    
    // Handle brightness command (0-1023 scale as configured in discovery)
    if (brightnessValue.length() > 0) {
        int brightness = brightnessValue.toInt();
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Channel brightness command: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " (0-1023 scale)" ANSI_COLOR_RESET, brightness);
        
        // Clamp to valid range 0-1023
        int originalBrightness = brightness;
        brightness = (brightness < 0) ? 0 : ((brightness > 1023) ? 1023 : brightness);
        if (brightness != originalBrightness) {
            cdebug_w(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_YELLOW "HA: Clamped brightness from " ANSI_COLOR_CYAN "%d" ANSI_COLOR_YELLOW " to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_YELLOW "" ANSI_COLOR_RESET, originalBrightness, brightness);
        }
        
        if (channelName == F("red")) {
            currentRaw.r = brightness;
            cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting red channel to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, brightness);
        } else if (channelName == F("green")) {
            currentRaw.g = brightness;
            cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting green channel to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, brightness);
        } else if (channelName == F("blue")) {
            currentRaw.b = brightness;
            cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting blue channel to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, brightness);
        } else if (channelName == F("warmwhite") || channelName == F("warm_white")) {
            currentRaw.ww = brightness;
            cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting warm white channel to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, brightness);
        } else if (channelName == F("coldwhite") || channelName == F("cool_white")) {
            currentRaw.cw = brightness;
            cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Setting cool white channel to " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, brightness);
        }
    }
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: New raw values - R:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " G:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " B:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " WW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " CW:" ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, 
            currentRaw.r, currentRaw.g, currentRaw.b, currentRaw.ww, currentRaw.cw);
    
    // Apply the changes
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Applying changes to LED controller" ANSI_COLOR_RESET);
    app.rgbwwctrl.setRAW(currentRaw);
    
    // Publish state update for this channel only
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Publishing state update for channel '" ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "'" ANSI_COLOR_RESET, channelName.c_str());
    publishChannelState(channelName, currentRaw);

    // Also publish the main light state to keep them in sync
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleChannelCommand: " ANSI_COLOR_BLUE "HA: Publishing main light state update" ANSI_COLOR_RESET);
    publishHAState(currentRaw, nullptr);
}

void AppMqttClient::handleHomeAssistantCommand(const String& message) {
    if (!_haEnabled) {
        return;
    }
    
    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Processing main light command: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, message.c_str());
    
    String state;
    String brightnessValue;
    String colorH;
    String colorS;
    String colorTempValue;
    String transitionValue;
    {
        Jsonrpc::Root requestRoot(rpcCodec().db());
        auto requestUpdate = requestRoot.update();
        if(!requestUpdate) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_RED "HA: Could not allocate ConfigDB request" ANSI_COLOR_RESET);
            return;
        }
        auto command = requestUpdate.toHaCommand();
        BufferInputStream input(message);
        const auto status = command.importFromStream(ConfigDB::Json::format, input);
        if(!status && !(status.error == ConfigDB::Error::FormatError &&
                status.code.formatError == ConfigDB::FormatError::NotInSchema)) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_RED "HA: Failed to parse command JSON: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED "" ANSI_COLOR_RESET, status.toString().c_str());
            return;
        }
        state = command.getState();
        brightnessValue = command.getBrightness();
        colorH = command.color.getH();
        colorS = command.color.getS();
        colorTempValue = command.getColorTemp();
        transitionValue = command.getTransition();
    }

    cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Command state: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, state.c_str());

    if(!app.api) {
        cdebug_w(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_YELLOW "HA command ignored: api not initialized" ANSI_COLOR_RESET);
        return;
    }

    float brightness = 100.0f;
    if(state == F("ON") && brightnessValue.length() > 0) {
        brightness = brightnessValue.toFloat();
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Brightness from HA: " ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE " (0-100 scale)" ANSI_COLOR_RESET, brightness);
    } else if(state != F("ON")) {
        brightness = 0;
    }

    float hue = 0;
    float saturation = 0;
    int colorTemperature = -1;
    if(state == F("ON") && (colorH.length() > 0 || colorS.length() > 0)) {
        hue = colorH.toFloat();
        saturation = colorS.toFloat();
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Color from HA - H: " ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "°, S: " ANSI_COLOR_CYAN "%.1f" ANSI_COLOR_BLUE "%%" ANSI_COLOR_RESET, hue, saturation);
    } else if(state == F("ON") && colorTempValue.length() > 0) {
        const int mireds = colorTempValue.toInt();
        colorTemperature = (mireds - 153) * 100 / 217;
        colorTemperature = (colorTemperature < 0) ? 0 : ((colorTemperature > 100) ? 100 : colorTemperature);
        HSVCT currentColor = app.rgbwwctrl.getCurrentColor();
        float currentHue, currentSaturation, currentValue;
        int currentTemperature;
        currentColor.asRadian(currentHue, currentSaturation, currentValue, currentTemperature);
        hue = currentHue;
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: color_temp from HA: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " mireds -> ct=" ANSI_COLOR_CYAN "%d" ANSI_COLOR_RESET, mireds, colorTemperature);
    } else if(state == F("ON")) {
        HSVCT currentColor = app.rgbwwctrl.getCurrentColor();
        float currentValue;
        int currentTemperature;
        currentColor.asRadian(hue, saturation, currentValue, currentTemperature);
    } else {
        HSVCT currentColor = app.rgbwwctrl.getCurrentColor();
        float currentValue;
        int currentTemperature;
        currentColor.asRadian(hue, saturation, currentValue, currentTemperature);
    }

    int transitionMs = 500;
    if(transitionValue.length() > 0) {
        transitionMs = transitionValue.toInt() * 1000;
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Transition time: " ANSI_COLOR_CYAN "%d" ANSI_COLOR_BLUE " ms" ANSI_COLOR_RESET, transitionMs);
    }

	String ledCommand;
    {
        Jsonrpc::Root commandRoot(rpcCodec().db());
        auto commandUpdate = commandRoot.update();
        if(!commandUpdate) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_RED "HA: Could not allocate ConfigDB command" ANSI_COLOR_RESET);
            return;
        }
        auto command = commandUpdate.toCommandRequestFields();
        command.setCmd(F("fade"));
        command.setT(transitionMs);
        command.hsv.setH(String(hue, 2));
        command.hsv.setS(String(colorTemperature >= 0 ? 0.0f : saturation, 2));
        command.hsv.setV(String(brightness, 2));
        if(colorTemperature >= 0) {
            command.hsv.setCt(String(colorTemperature));
        }
        MemoryDataStream commandStream;
        ConfigDB::ExportOptions exportOptions;
        exportOptions.asObject = false;
        if(ConfigDB::Json::format.exportToStream(command, commandStream, exportOptions) == 0 ||
           !commandStream.moveString(ledCommand)) {
            cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_RED "HA: Could not encode ConfigDB command" ANSI_COLOR_RESET);
            return;
        }
	}
	cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: Sending to LED controller: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_BLUE "" ANSI_COLOR_RESET, ledCommand.c_str());
	MemoryDataStream input{std::move(ledCommand)};
	String errorMsg;
	if(!app.api->dispatchCommandFromStream(F("color"), input, errorMsg, false)) {
        cdebug_e(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_RED "HA: LED controller error: " ANSI_COLOR_CYAN "%s" ANSI_COLOR_RED "" ANSI_COLOR_RESET, errorMsg.c_str());
    } else {
        cdebug_i(APPMQTTCLIENT, "AppMqttClient::handleHomeAssistantCommand: " ANSI_COLOR_BLUE "HA: LED controller command processed successfully" ANSI_COLOR_RESET);
    }
    
    // Publish state update after processing
    publishHAState(app.rgbwwctrl.getCurrentOutput(), nullptr);
}

// Helper methods for dynamic color mode support
int AppMqttClient::getCurrentColorMode() {
    AppConfig::Color color(*app.cfg);
    return color.getColorMode();
}

void AppMqttClient::getActiveChannelNames(Vector<String>& channels) {
    channels.clear();

    // Use pin config logic from ledctrl.cpp
    AppConfig::General general(*app.cfg);
    AppConfig::Hardware hardware(*app.cfg);

    String pinConfigName = general.getCurrentPinConfigName();
    String SoC = SOC;
    bool found = false;

    if (hardware.pinconfigs.getItemCount() > 0) {
        for (auto pinconfig : hardware.pinconfigs) {
            if (pinconfig.getName() == pinConfigName && pinconfig.getSoc() == SoC) {
                found = true;
                for (auto channel : pinconfig.channels) {
                    String channelName = channel.getName();
                    if (channelName.length() > 0) {
                        channels.addElement(channelName);
                    }
                }
                break;
            }
        }
    }

    // Fallback to default names if not found
    if (!found || channels.count() == 0) {
        int colorMode = getCurrentColorMode();

        // All modes have RGB
        channels.addElement(F("red"));
        channels.addElement(F("green"));
        channels.addElement(F("blue"));

        // Add white channels based on mode
        switch (colorMode) {
            case 1: // RGBWW
                channels.addElement(F("warm_white"));
                break;
            case 2: // RGBCW
                channels.addElement(F("cool_white"));
                break;
            case 3: // RGBWWCW
                channels.addElement(F("warm_white"));
                channels.addElement(F("cool_white"));
                break;
            default: // RGB
                break;
        }
    }
}

void AppMqttClient::getSupportedColorModes(Vector<String>& modes) {
    modes.clear();
    
    // Primary mode is HSV (hue + saturation)
    modes.addElement(F("hs"));
    
    int colorMode = getCurrentColorMode();
    
    // Add white color modes for modes that support white channels
    if (colorMode == 1 || colorMode == 3) { // RGBWW or RGBWWCW
        modes.addElement(F("color_temp"));
    }
}