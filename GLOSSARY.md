# Lightinator Firmware

Firmware for an ESP8266/ESP32 RGBWW lighting controller that exposes configured lights and optional hardware extensions over HTTP/WebSocket, MQTT, and local event interfaces.

## Language

**Virtual Light**:
A user-configured light exposed by the controller as one controllable light unit. A controller may expose multiple **Virtual Lights**; each has a **Light ID**, **Light Name**, **Light Index**, and a light type/output configuration.
_Avoid_: channel group, LED strip

**Light ID**:
The stable string identifier of a **Virtual Light**. In 5.1 firmware, command resolution can verify a supplied `light_id` against the selected **Virtual Light**'s **Light ID**.
_Avoid_: name

**Light Name**:
The human-readable label of a **Virtual Light**. In 5.1 firmware it is not the selector used for command lookup.
_Avoid_: Light ID

**Light Index**:
The numeric selector used to address a **Virtual Light** in commands and events. It is stable configuration identity (not array position), but command lookup in 5.1 firmware resolves by **Light Index** or by **Default Light** when omitted.
_Avoid_: array position, slot

**Default Light**:
The **Virtual Light** selected when a command omits a light selector. When any **Virtual Light** is configured, exactly one must be marked as the **Default Light**.

**Board Profile**:
The selected board catalog entry copied into device configuration as a snapshot. Runtime hardware setup reads the selected **Board Profile** snapshot, not the catalog.

**Extension**:
An optional hardware/software capability module compiled or configured into the firmware (for example a sensor or display). An **Extension** may expose its own configuration, endpoints, and measurements.
_Avoid_: plugin

**Extension instance**:
A configured, named occurrence of an **Extension** type on a device. One **Extension** type may have multiple **Extension instances** (for example one per detected I2C sensor address); each has its own identity and configuration.

**ExtensionRegistry**:
The module that enumerates registered **Extension instances**, probes their presence, and drives their lifecycle. It is a directory, not a dispatch mechanism: concrete **Extensions** keep their own APIs and handlers.
_Avoid_: plugin registry, dynamic loading

**Extension provider**:
The adapter through which a concrete **Extension** exposes its shared registry API (identity, presence probing, lifecycle) to the **ExtensionRegistry**. Each **Extension** may additionally expose its own type-specific API beyond that shape.

**PWM Light**:
A **Virtual Light** whose output is driven by controller PWM channels.

**Addressable Light**:
A planned **Virtual Light** kind whose output maps to pixels on one or more **Physical Strings**, with per-light logical state/effects composed before physical output.
_Avoid_: FastLED light

**Physical String**:
A planned physical addressable LED output resource (data/clock pins, chipset/protocol, pixel count, color order) that may be shared by **Addressable Light** segments.

**Segment**:
A planned contiguous range of pixels on a **Physical String** assigned to one **Addressable Light**; segment order/direction defines that light's logical pixel sequence.

**Boot Health**:
The startup subsystem that owns crash-evidence capture, crash-loop decisions, and healthy-boot marking. It uses platform adapters for persistence and exposes decisions to startup rather than scattering platform checks through the application.

**Crash Evidence**:
A saved record from the previous abnormal boot. On ESP8266 it is an RTC-memory stack dump; on ESP32 it is a flash coredump descriptor.

**Boot State Store**:
The abstract persistence seam behind **Boot Health** for crash-loop counters and switch counts. RTC or other retained memory backs it on targets; tests use a fake store.

**Crash Loop Guard**:
The **Boot Health** component that counts unexpected reboots, decides whether to switch ROM or stop switching, and resets the count after a healthy boot.

**Healthy Boot**:
A boot that stayed up long enough for **Boot Health** to clear crash-loop counters and switch counts.
