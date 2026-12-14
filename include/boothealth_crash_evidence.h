#pragma once

#include <boothealth.h>

#ifdef ARCH_ESP8266
#include <user_interface.h>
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

static_assert(sizeof(Esp8266CrashDump) == (CrashEvidence::MaxStackWords + 10) * sizeof(uint32_t),
			  "Esp8266CrashDump must fit RTC slot");

class Esp8266RtcCrashEvidenceStore : public ICrashEvidenceStore {
public:
	static constexpr uint32_t Magic = 0xDEADBEEFu;
	static constexpr uint32_t MagicOverflow = 0xDEADBEF0u;
	static constexpr uint8_t RtcSlot = 64; // 64 * 4 = 256 bytes into RTC user memory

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

inline ICrashEvidenceStore& platformCrashEvidenceStore()
{
#ifdef ARCH_ESP8266
	static Esp8266RtcCrashEvidenceStore store;
	return store;
#else
	static NullCrashEvidenceStore store;
	return store;
#endif
}
