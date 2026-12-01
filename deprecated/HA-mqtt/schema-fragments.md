# Removed schema and info-API fragments

These fragments were removed from the main project together with the
HA-MQTT code. Restore them (alongside `homeassistant.cfgdb`, `mqtt-ha.cpp`
and `mqtt-ha.h`) to revive the feature. See `README.md` in this directory.

## params.cfgdb

`info-static-params` and `info-full-params` both carried:

```json
"homeassistant": { "$ref": "homeassistant/$defs/homeassistant-info" },
```

## jsonrpc.cfgdb

Entries removed from the payload `oneOf` list:

```json
{
    "$ref": "homeassistant/$defs/ha-channel-command",
    "title": "ha_channel_command"
},
{
    "$ref": "homeassistant/$defs/ha-command",
    "title": "ha_command"
},
{
    "$ref": "homeassistant/$defs/ha-state-color-temp",
    "title": "ha_state_color_temp"
},
{
    "$ref": "homeassistant/$defs/ha-state-hs",
    "title": "ha_state_hs"
},
{
    "$ref": "homeassistant/$defs/ha-channel-state",
    "title": "ha_channel_state"
},
{
    "$ref": "homeassistant/$defs/ha-discovery-main",
    "title": "ha_discovery_main"
},
{
    "$ref": "homeassistant/$defs/ha-discovery-channel",
    "title": "ha_discovery_channel"
},
```

## app-config.cfgdb

Removed from `network.mqtt.properties` (persistent config —
`network.mqtt.homeassistant.*` keys in stored configs are ignored after
removal):

```json
"homeassistant": {
  "type": "object",
  "properties": {
    "enable": {
      "type": "boolean",
      "default": true
    },
    "discovery_prefix": {
      "type": "string",
      "default": "homeassistant"
    },
    "node_id": {
      "type": "string",
      "default": ""
    }
  }
}
```

## schema/json-rpc-api.cfgdb

`infoV2Result`: `"homeassistant"` removed from the `required` array and

```json
"homeassistant": { "type": "object", "additionalProperties": true },
```

removed from `properties`.

## app/apihandler.cpp (info handler, fillCommon lambda)

```cpp
value.homeassistant.setEnabled(mqttEnabled && network.mqtt.homeassistant.getEnable());
value.homeassistant.setDiscoveryPrefix(mqttEnabled ? network.mqtt.homeassistant.getDiscoveryPrefix() : String::nullstr);
value.homeassistant.setNodeID(mqttEnabled ? network.mqtt.homeassistant.getNodeId() : String::nullstr);
```

## app/application.cpp (startNetworkServices)

The MQTT client id was seeded from the HA node id before falling back to the
device name / MAC:

```cpp
String mqttClientId = network.mqtt.homeassistant.getNodeId();
if(mqttClientId.length() > 0) {
    cdebug_i(APPLICATION, "Application::startNetworkServices: mqtt client id: %s", mqttClientId.c_str());
} else {
    ...
}
```

## app-config/network.json (host-emulator seed data)

```json
"homeassistant": {"enable": true, "discovery_prefix": "homeassistant", "node_id": null}
```
