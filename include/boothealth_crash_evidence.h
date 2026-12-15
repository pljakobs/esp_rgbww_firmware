#pragma once

#include <boothealth.h>
#include <cstdint>

#ifdef ARCH_ESP8266
#include <RGBWWCtrl.h>
#include <user_interface.h>
#endif

#ifdef ARCH_ESP32
#include <esp_core_dump.h>
#include <esp_err.h>
#endif

#ifdef ARCH_ESP8266
struct Esp8266CrashDump {
	uint32_t magic;
	uint32_t reason;
	uint32_t exccause;
	uint32_t epc1, epc2, epc3;
	uint32_t excvaddr, depc;
	uint32_t stackBase;
	uint32_t stackCount;
	uint32_t stackWords[CrashEvidence::MaxStackWords];
};

static_assert(sizeof(Esp8266CrashDump) == (CrashEvidence::MaxStackWords + CRASH_METADATA_WORDS) * sizeof(uint32_t),
			  "Esp8266CrashDump must fit RTC slot");

class Esp8266RtcCrashEvidenceStore : public ICrashEvidenceStore {
public:
	static constexpr uint32_t Magic = CRASH_RTC_MAGIC;
	static constexpr uint32_t MagicOverflow = CRASH_RTC_MAGIC_OVERFLOW;
	static constexpr uint8_t RtcSlot = CRASH_RTC_SLOT;

	CrashEvidence read() override
	{
		CrashEvidence evidence{};
		Esp8266CrashDump dump{};
		system_rtc_mem_read(RtcSlot, &dump, sizeof(dump));
		if(dump.magic != Magic && dump.magic != MagicOverflow) {
			return evidence;
		}
		evidence.present = true;
		evidence.stackOverflow = (dump.magic == MagicOverflow);
		evidence.reason = dump.reason;
		evidence.exccause = dump.exccause;
		evidence.epc1 = dump.epc1;
		evidence.epc2 = dump.epc2;
		evidence.epc3 = dump.epc3;
		evidence.excvaddr = dump.excvaddr;
		evidence.depc = dump.depc;
		evidence.stackBase = dump.stackBase;
		evidence.stackCount = dump.stackCount > CrashEvidence::MaxStackWords ? CrashEvidence::MaxStackWords : dump.stackCount;
		for(uint32_t i = 0; i < evidence.stackCount; ++i) {
			evidence.stackWords[i] = dump.stackWords[i];
		}
		return evidence;
	}

	void clear() override
	{
		uint32_t magic = 0;
		system_rtc_mem_write(RtcSlot, &magic, sizeof(magic));
	}
};
#endif

#ifdef ARCH_ESP32
class Esp32CoredumpCrashEvidenceStore : public ICrashEvidenceStore {
public:
	CrashEvidence read() override
	{
		CrashEvidence evidence{};
		size_t address = 0;
		size_t size = 0;
		if(esp_core_dump_image_get(&address, &size) != ESP_OK) {
			return evidence;
		}
		evidence.present = true;
		evidence.coredump = true;
		evidence.coredumpAddress = static_cast<uint32_t>(address);
		evidence.coredumpSize = static_cast<uint32_t>(size);
		return evidence;
	}

	void clear() override { esp_core_dump_image_erase(); }
};
#endif

inline ICrashEvidenceStore& platformCrashEvidenceStore()
{
#if defined(ARCH_ESP8266)
	static Esp8266RtcCrashEvidenceStore store;
	return store;
#elif defined(ARCH_ESP32)
	static Esp32CoredumpCrashEvidenceStore store;
	return store;
#else
	static NullCrashEvidenceStore store;
	return store;
#endif
}
