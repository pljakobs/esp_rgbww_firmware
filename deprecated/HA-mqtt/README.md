# Parked: Home Assistant MQTT discovery integration

The firmware's native Home Assistant MQTT integration (auto-discovery,
state/command topics per light and per channel) was **neither complete nor
tested** and has been removed from the main project. Home Assistant support
is provided by the dedicated custom component
([Lightinator_HA_module](https://github.com/pljakobs/Lightinator_HA_module)),
which uses the JSON-RPC WebSocket and HTTP REST APIs instead of MQTT.

## Contents

| File | Origin |
|---|---|
| [homeassistant.cfgdb](homeassistant.cfgdb) | Project root — ConfigDB schemas for HA MQTT discovery, state, and command payloads |
| [HOMEASSISTANT_INTEGRATION.md](HOMEASSISTANT_INTEGRATION.md) | Project root — design/debugging notes for the MQTT integration |
| [mqtt-ha.cpp](mqtt-ha.cpp) | Extracted from `app/mqtt.cpp` — all HA member functions plus the hook points (documented in the file header) |
| [mqtt-ha.h](mqtt-ha.h) | Extracted from `include/mqtt.h` — HA declarations and members of `AppMqttClient` |
| [schema-fragments.md](schema-fragments.md) | Fragments removed from `params.cfgdb`, `jsonrpc.cfgdb`, `app-config.cfgdb`, `schema/json-rpc-api.cfgdb`, `app/apihandler.cpp`, `app/application.cpp` |

The matching frontend code (MQTT settings card HA section, i18n strings,
info-store field) was parked in `deprecated/HA-mqtt/` of the
`esp_rgb_webapp2` repository.

## What was removed from the live code

- `network.mqtt.homeassistant.{enable,discovery_prefix,node_id}` config keys
  (persistent config; leftover keys in stored configs are ignored)
- `homeassistant` object in the `info` JSON-RPC result and `/info` projections
- HA discovery/state/command publishing and command handling in
  `AppMqttClient`
- `homeassistant.cfgdb` from ConfigDB code generation (picked up by the
  root `*.cfgdb` wildcard)

## Reviving

1. Move `homeassistant.cfgdb` back to the project root.
2. Re-apply the schema fragments from `schema-fragments.md`.
3. Re-add the code from `mqtt-ha.h` / `mqtt-ha.cpp` to `include/mqtt.h` /
   `app/mqtt.cpp`, including the hook points listed in the `mqtt-ha.cpp`
   header.
4. Regenerate the API projections: `node tools/generate-api-schemas.mjs`.
5. Restore the frontend pieces from the webapp repository's
   `deprecated/HA-mqtt/`.
