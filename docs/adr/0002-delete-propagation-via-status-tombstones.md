# Delete propagation via status-flag tombstones in app-data

Clients (WebUI, Home Assistant integration) sync Presets, Scenes, and Groups by exporting/importing the whole `app-data` ConfigDB over `GET/POST /data`. Deletes were previously expressed by omitting an item, which a stale controller could resurrect by re-exporting its lagging data (the stale-delete problem, webapp #360). We decided to represent deletes as tombstones: a reusable `status` flag on the item itself, with entries staying in the existing arrays — no new endpoints, no category timestamps.

The firmware has no reliable wall clock (only time-since-boot until NTP syncs, and NTP may be unavailable), so per-item `ts` values are client-issued and advisory only; correctness must not depend on clock comparison. Tombstones make deletes authoritative regardless of skew: a controller that re-exports a tombstoned item propagates the deletion instead of reviving it.

## Status lifecycle

`status` is a string on each syncable item (Preset, Scene, Group):

- `new` — created, not yet fully propagated (set by the creating client)
- `updated` — edited, not yet fully propagated (set by the editing client)
- `active` — propagated and usable (set by the convergence client, never by firmware)
- `deleting` — deletion not yet fully propagated (set by the deleting client)
- `deleted` — deletion propagated to all reachable controllers; may be removed locally and is no longer synced

Acting clients write only the intent states (`new`, `updated`, `deleting`); the convergence client (webapp or HA integration) promotes `new`/`updated` → `active` and completes `deleting` → `deleted` once all reachable controllers confirmed. Editing a `deleting` item revives it to `updated`. The firmware itself never transitions status — it stores and exports whatever a client imports.

## Schema transition

ConfigDB JSON import is schema-strict: unknown keys fail the whole import with `FormatError::NotInSchema`. Therefore `status` must be added to the item schemas in `app-data.cfgdb` (scenes, groups, presets) before any client may send it; absent `status` means `active`, so existing stored objects need no migration. Clients must version-gate: tombstone semantics are only used when every controller runs status-capable firmware (≥ 5.3); against older firmware the client falls back to legacy best-effort deletes and warns.

## Sync protocol contract (normative for all writers)

Any client that writes app-data (WebUI today, Home Assistant integration next) must:

1. Acquire the distributed sync lock (`sync-lock` cfgdb key: `{id, ts}` with expiry) before syncing; always release it, even on failure.
2. Collect: `GET /data` from every known controller; record per-controller outcome (synced / stale / failed).
3. Reconcile: merge per item id, newest `ts` wins (advisory); tombstones (`deleting`/`deleted`) win over live items; a stale controller's lagging data must never overwrite newer swarm state.
4. Push: `POST /data` the reconciled state to every reachable controller; unreachable controllers are marked stale and retried on rejoin — including completion of pending deletions.
5. Promote: after full confirmation, promote `new`/`updated` → `active` and complete `deleting` → `deleted` (locally removable).

## Considered Options

- **Category-level timestamps** (a `ts` per category, delete = older category ts): rejected — requires trustworthy clocks the firmware does not have, and still cannot distinguish "stale export" from "concurrent edit" without the lock.
- **Separate tombstone list per category**: rejected — a second structure to keep in sync, and it would need its own schema entries anyway; a status flag on the item reuses the existing arrays and propagates with zero new endpoints.
- **Boolean `deleted` flag**: rejected in favor of the multi-state `status` enum, which also carries propagation state (`new`/`updated`) and is extensible.

## Consequences

- The webapp's sync logic moves into a dedicated convergence module (see the cross-referencing ADR in esp_rgb_webapp2); the firmware stays a dumb store.
- Tombstone garbage collection is a client responsibility: entries in `deleting`/`deleted` state may be dropped once all reachable controllers confirmed, never while a controller is stale.
- Mixed-version swarms are handled by client-side version gating, not by firmware tolerance — a 5.0/5.1/5.2 controller will reject payloads containing `status`.