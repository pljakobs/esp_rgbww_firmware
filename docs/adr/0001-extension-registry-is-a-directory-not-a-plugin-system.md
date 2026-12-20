# ExtensionRegistry is a directory, not a plugin system

The ExtensionRegistry exists for presence probing, lifecycle handling, and enumeration of Extension instances — not for dispatching into extensions. This is firmware: all extension code is present at build time, and anything not built is not available at runtime, so there is nothing to "load". Concrete Extensions keep their own type-specific APIs, handlers, and frontend cards; the registry only knows the shared provider API (identity, `probeNext()` discovery cursor, lifecycle).

## Considered Options

- **Capability-based dispatch** (registry routes actions to extensions via declared capabilities): rejected — extensions are heterogeneous (spectral measurement, flicker capture, power readings) and the core would need special code per extension anyway; the abstraction would be counter-productive.
- **Dynamic/runtime loading**: not applicable to firmware; build-time selection (`HAS_*_EXTENSION`) already defines availability.

## Consequences

- Discovery is adapter-owned: each extension adapter knows its configurable addresses/IDs and answers `probeNext()` with newly found instances (or exhaustion), so the registry never scans buses itself. This also leaves room for future two-wire devices exposing readable hardware IDs.
- ConfigDB stores per-type arrays of instances keyed by hardware locator (I2C address today), each with a user-editable name; the registry re-matches discovered instances to stored entries by locator on boot.
- Multi-instance support (e.g. several INA219 sensors, one per address) is additive on this shape rather than a rewrite.