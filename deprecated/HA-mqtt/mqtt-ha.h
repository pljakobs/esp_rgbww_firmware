/*
 * PARKED CODE — Home Assistant MQTT discovery support (incomplete, untested)
 *
 * Declarations and members removed from include/mqtt.h (class AppMqttClient)
 * when the HA-MQTT integration was removed from the main project.
 * See deprecated/HA-mqtt/README.md.
 */

// public:
    void initHomeAssistant();
    void handleHomeAssistantCommand(const String& message);

// private:
    // Home Assistant specific
    bool _haEnabled = false;
    String _haDiscoveryPrefix;
    String _haNodeId;
    String _haUniqueId;
    String _haObjectId;
    bool _haConfigPublished = false;

    // Home Assistant methods
    void publishHomeAssistantConfig();
    void publishHAState(const ChannelOutput& raw, const HSVCT* pHsv);
    void processHACommand(const String& message);
    void publishChannelConfig(const String& channelName);
    void publishChannelState(const String& channelName, const ChannelOutput& raw);
    void handleChannelCommand(const String& channelName, const String& message);

    // Helper methods for dynamic color mode support
    int getCurrentColorMode();
    void getActiveChannelNames(Vector<String>& channels);
    void getSupportedColorModes(Vector<String>& modes);
