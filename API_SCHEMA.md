# Lightinator API Schema Bundle

This bundle is inferred from the current firmware and `esp_rgb_webapp2` implementations. It is marked `inferred` until shared contract fixtures pass against both sides.

## Authoritative Inputs

- `app-config.cfgdb` defines the persistent `/config` object.
- `app-data.cfgdb` defines the persistent `/data` object.
- `pins.cfgdb` defines the separate SoC GPIO capability ConfigDB.
- `defs.cfgdb` defines reusable ConfigDB values.
- `json-rpc-api.cfgdb` defines the transient HTTP payload, JSON-RPC envelope, result, and server-event ConfigDB classes.
- `api.json` maps HTTP operations and JSON-RPC methods/events to payload definitions.
- `openapi.json` defines HTTP paths, methods, query parameters, authentication, statuses, and payload references.
- `hardware-catalog.json.gz` is the versioned board/template catalog served by `GET /catalog`; `soc-pins.json` seeds the firmware-only pin capability DB.

`AppConfig`, `AppData`, and the transient `Api` workspace are separate ConfigDB databases. The API schema references the two persistent cfgdb roots; it does not copy their properties into `json-rpc-api.cfgdb` and does not generate one combined database.

Do not add HTTP retry, controller selection, authentication prompting, or WebSocket lifecycle policy to generated clients. Those remain responsibilities of the frontend transport services.

## Generated Artifacts

Run:

```bash
node tools/generate-api-schemas.mjs
```

This writes:

- `json-rpc-api.schema.json`
- `schema/app-config.schema.json`
- `schema/app-data.schema.json`
- `api-version.json`
- `openapi.generated.json` and its deterministic gzip copy `openapi.generated.json.gz`

The generated OpenAPI 3.1 document combines HTTP metadata from `openapi.json`
with payload projections from the ConfigDB sources. All schema references are
local to the document. HTTP paths, query parameters, and authentication cannot
be inferred from ConfigDB alone and remain maintained in `openapi.json`.

Firmware serves `GET /api/docs` (also `/api/docs/`) and `GET /api/openapi.json`,
using the same conditional Basic authentication as the other API endpoints.
Both support HEAD. The specification is streamed gzip-compressed from flash;
it does not depend on a webapp installation. The docs page loads pinned Swagger
UI 5.31.0 assets from jsDelivr, so viewing the UI requires internet access.
The specification and Try it out requests stay on the controller's origin;
no external validator is used and authorization is not persisted in storage.

Workflow Validation regenerates, tests, and lints the OpenAPI document, checks
for stale committed outputs, and uploads an `api-documentation` artifact. Its
HTML page can also load the adjacent specification for browsing when hosted
together. Use the controller's `/api/docs` page for same-origin Try it out.

These files are read-only projections of the cfgdb sources for tools which cannot load the `.cfgdb` extension or ConfigDB-specific keywords. They are never firmware database inputs. The normalizer converts ConfigDB `$defs` and cross-file references into Draft-07 `definitions`, removes ConfigDB-only generator keywords, and embeds shared definitions where required. `api-version.json` hashes both authoritative cfgdb sources and their projections so source/projection drift is detectable.

`make configdb-rebuild` runs `api-schema-rebuild` first, then generates C++ from the checked-in `.cfgdb` sources. The generated transient API class comes from `json-rpc-api.cfgdb`; the `.schema.json` file is not used for firmware code generation.

Generation is deterministic. Frontend CI should regenerate these files and fail when the working tree changes.

## Validation

```bash
node tools/generate-api-schemas.mjs
python -c 'import json; from jsonschema import Draft7Validator; files=["api-manifest.schema.json","json-rpc-api.cfgdb","json-rpc-api.schema.json","schema/app-config.schema.json","schema/app-data.schema.json"]; schemas=[json.load(open(path)) for path in files]; [Draft7Validator.check_schema(schema) for schema in schemas]; Draft7Validator(schemas[0]).validate(json.load(open("api.json")))'
node --test .github/tests/test_openapi.mjs
npx --yes @redocly/cli@2.12.0 lint openapi.generated.json --extends=minimal
```

Warnings about unused definitions are expected because the normalized ConfigDB schemas intentionally contain the complete shared definition set.

## Frontend Inputs

The frontend generator consumes:

- `api.json` for JSON-RPC method/result/event associations.
- `openapi.json` for HTTP operations.
- `json-rpc-api.cfgdb` as the authoritative transient API schema.
- `json-rpc-api.schema.json` only as its generated browser-compatible projection for transient payload validators.
- `app-config.cfgdb` and `app-data.cfgdb` as the authoritative persistent database schemas.
- `schema/app-config.schema.json` and `schema/app-data.schema.json` only as generated browser-compatible projections of those cfgdb schemas.
- `api-version.json` for compatibility and cache checks.

Generate strict Ajv standalone validators with coercion, defaults, and property removal disabled. UI normalization remains handwritten and runs before outbound validation; inbound firmware data is never normalized into validity.

## Inferred Compatibility

### Persistent scene targets

Scene settings in `/data` accept optional `light` and `light_id` fields beside
`controller_id`, `pos`, `color` and `transition`. They do not belong inside the
stored colour union:

```json
{
  "controller_id": "controller-uuid",
  "light": 1,
  "light_id": "light-uuid",
  "pos": 0,
  "color": { "hsv": { "h": 30, "s": 80, "v": 60, "ct": 2700 } },
  "transition": { "cmd": "fade", "t": 1000 }
}
```

Omitted selectors default to `light: -1` and `light_id: ""`, preserving legacy
default-light targeting. ConfigDB exports may include these default values.
As with other empty ConfigDB strings, an unset `light_id` can be exported as
`null`; absent, empty and null UUIDs mean no UUID guard. Combined with `light: -1`
they preserve default-light targeting.
Scene storage does not validate selectors against the storing controller's
lights: a setting can target another controller.

An explicit UUID identifies the saved target; playback clients must resolve its
current index and must not fall back to the default if the UUID is missing.
When constructing a color command, clients copy the resolved selectors from the
setting onto each command, outside its `hsv` or `raw` value. Group animation steps
by controller and light, not controller alone.

This is an additive 5.1 storage extension. Unmodified 5.0 controllers continue to
use unqualified steps; preservation of extended steps on 5.0 is not guaranteed by
this schema and must be checked before replicating those steps to legacy stores.

### Controller-local per-light preset swatches

`/info.rgbww.preset_light_favorites: true` advertises the 5.1 preset extension.
Clients must check this flag before saving per-light membership or indexed RAW
presets. Older 5.1 firmware must report an upgrade requirement rather than silently
discarding the metadata. No changes are required on the 5.0 firmware line.

Presets remain shared within one controller. Each preset can carry independent
UUID-keyed favorite overrides:

```json
{
  "id": "preset-1", "name": "Warm", "favorite": true,
  "color": { "hsv": { "h": 0, "s": 0, "v": 60, "ct": 2700 } },
  "light_favorites": [
    { "light_id": "uuid-one", "favorite": true },
    { "light_id": "uuid-two", "favorite": false }
  ]
}
```

An explicit override takes precedence, including `false`. Without an override,
the existing `favorite` flag applies only to the configured default light (or
the single legacy 5.0 light). It must not be copied to every 5.1 light.
Changing membership preserves the preset color, identity, other lights' overrides
and controller-local scope. Deleting a preset removes it for every light on that
controller; removing a star only changes membership for that light.

Indexed RAW presets use `raw_channels: [250, 750]` and `light_type: "WWCW"`.
RAW commands and presets use linear 0-1023 intensity values, scaled to the PWM
range without CIE mapping or per-channel brightness correction. HSV retains
both corrections.
A nonempty `raw_channels` takes precedence over the stored `color` union; its
length must match the source profile and values are integers from 0 to 1023.
Apply it only to a matching profile. Empty `raw_channels` uses the ordinary
`color` representation. Preserve HSV temperature/brightness and RAW white values
when applying a swatch; clients resolve UUIDs to current indexes at execution time.
Preset timestamps use Unix seconds, fitting ConfigDB's signed integer storage.
Writes require readback verification. There is no cross-client compare-and-swap
guarantee; clients should read the latest preset before changing one membership.

### Sync-lifecycle status flag

Presets, groups and scenes in `/data` carry an optional `status` field describing
their sync lifecycle (ADR 0002):

```json
{ "id": "preset-1", "name": "Warm", "status": "active" }
```

Allowed values are `new`, `updated`, `active`, `deleting` and `deleted`; an
absent `status` means `active`. The field is additive: older clients ignore it
and older firmware drops it on import. Sync clients use it to propagate deletes
reliably — an object marked `deleting`/`deleted` is a tombstone that must not be
resurrected by replication from another controller, and clients promote
`new`/`updated` objects to `active` once they are confirmed on all reachable
controllers. Firmware itself does not interpret the flag; it stores and exports
it verbatim.

### Animation capacity

Queue depth is already advertised by `/info` as `rgbww.queuesize`; no new
capacity endpoint is needed. It is the number of pending individual commands
per channel queue, not bytes, batches or a shared budget across all lights. The
currently executing animation is outside the pending queue.

Clients must account for each affected channel when preloading an animation.
Sequences fitting the queues are candidates for controller-resident playback;
longer sequences require an active client to supply further commands. Capacity
alone is not available headroom or an admission acknowledgement: safe streaming
also needs progress/admission handling. Do not equate transport chunking with
queue capacity or claim independent looping playback without testing requeue
behavior.

Validation for this extension:

```bash
python -m unittest discover -s .github/tests -p test_scene_schema.py -v
python -m pytest tests/test_scene_storage.py -q
```

The second command requires `SMING_HOME` and the existing Host toolchain. It
builds an isolated test application using the real ConfigDB schemas and checks
store import, selector mutation, disk reload and export/import without network
access or live controllers. It does not exercise the HTTP `/data` endpoint.

### Command compatibility

- One authenticated WebSocket can subscribe to both `runtime_info` and `lights`
  using `{"method":"subscribe","params":{"channel":"lights"},"id":1,"jsonrpc":"2.0"}`.
  The `lights` channel multiplexes all configured lights; no per-light sockets
  or subscriptions are needed. Unsubscribe uses the same channel name.
- `light_state` notifications contain `light` (numeric API index), `light_id`
  (persistent UUID) and `state` (the same HSV-or-RAW object returned by `/color`).
  Changes on non-default lights are included, at most five updates per second
  per light. One changed light is published per LED tick, round-robin, to bound
  output bursts. Legacy unindexed `color_event` broadcasts remain unchanged.
- `lights_changed` notifies subscribers after successful hardware configuration
  activation, including deletion of all lights. Its `revision` is a hint to
  reread `/config`, not a replacement for UUID identity.
- Commands may supply `light_id` alongside `light`. Firmware rejects a mismatched
  UUID before touching the selected output, so clients subscribed to changes
  can safely avoid exporting `/config` before every command. This guard is
  supported together with the `lights` subscription; older firmware rejects
  that subscription and requires the legacy discovery/command path.
- JSON-RPC `color` is overloaded: empty params read color state, while non-empty params execute a color command. `getColor` is the unambiguous read alias.
- HTTP light operations accept `?light=N`; HTTP command JSON, WebSocket and MQTT JSON accept `"light": N`. If both HTTP selectors are present they must agree. Omitted selectors resolve only the unique configured `is_default` light.
- `hsv` carries HSVCT for every type; each profile consumes only its meaningful components. Raw writes use named `r/g/b/ww/cw` fields for RGB-family types and a pin-ordered array for `WWCW`, `WW`, `CW` and `SINGLE`. Missing array entries and `null` leave channels unchanged; `0` turns a channel off.
- Raw readback/events use the same direct object-or-array shape. ConfigDB's internal `named`/`indexed` discriminator is removed at the wire boundary.
- The firmware accepts aliases such as `getInfo`, `getNetworks`, `on`, and `off`; generated clients should emit canonical names.
- The frontend currently probes JSON-RPC `hosts`, but the WebSocket handler cannot send the stream response and returns method-not-found. The frontend then falls back to `GET /hosts`; `hosts` is therefore not listed as a JSON-RPC method.
- JSON-RPC request IDs generated by the frontend are integers. Firmware preserves string IDs for compatibility, but string IDs are outside the generated canonical contract.
- Color command values are numeric in the generated canonical contract. Current firmware also accepts legacy relative-value strings; those remain a compatibility parser feature because ConfigDB cannot generate scalar unions.
- HTTP Basic authentication is conditional on `security.api_secured`. JSON-RPC uses a SHA-256 challenge response and returns error `-32001` when authentication is required or fails.
- Firmware currently maps unsupported HTTP methods to status 400 rather than 405.
- `/update` is unavailable on Host builds.

Before changing status from `inferred` to `stable`, capture accepted and rejected payload fixtures from firmware integration tests and run them through the generated frontend validators.