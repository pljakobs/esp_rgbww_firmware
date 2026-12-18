#include <BootHealth/BootHealth.h>
#include "boot_health_test_support.h"

using namespace boothealth;

namespace
{

class FakeCrashEvidenceStore : public ICrashEvidenceStore {
public:
	CrashEvidence next{};
	unsigned readCount = 0;
	unsigned clearCount = 0;

	CrashEvidence read() override
	{
		++readCount;
		return next;
	}

	void clear() override { ++clearCount; }
};

NullBootStateStore bootState;
NullBootPartitionSelector partitions;
NullRebooter rebooter;
}

int main()
{
	{
		FakeCrashEvidenceStore store;
		BootHealth bootHealth(store, bootState, partitions, rebooter);
		bootHealth.captureCrashEvidence();
		require(store.readCount == 1, "capture reads store once");
		require(!bootHealth.hasCrashEvidence(), "no evidence by default");
		require(bootHealth.crashEvidence().reason == 0, "default reason is zero");
	}

	{
		FakeCrashEvidenceStore store;
		store.next.present = true;
		store.next.reason = 2;
		store.next.exccause = 28;
		store.next.epc1 = 0x40201010;
		store.next.epc2 = 0x40202020;
		store.next.epc3 = 0x40203030;
		store.next.excvaddr = 0x00000000;
		store.next.depc = 0x40204040;
		store.next.stackBase = 0x3fffff00;
		store.next.stackCount = 2;
		store.next.stackWords[0] = 0x11111111;
		store.next.stackWords[1] = 0x22222222;
		BootHealth bootHealth(store, bootState, partitions, rebooter);
		bootHealth.captureCrashEvidence();
		require(bootHealth.hasCrashEvidence(), "valid evidence reported");
		const auto& ev = bootHealth.crashEvidence();
		require(ev.reason == 2, "reason preserved");
		require(ev.exccause == 28, "exccause preserved");
		require(ev.epc1 == 0x40201010, "epc1 preserved");
		require(ev.stackCount == 2, "stack count preserved");
		require(ev.stackWords[1] == 0x22222222, "stack words preserved");
		bootHealth.clearCrashEvidence();
		require(store.clearCount == 1, "clear delegates to store");
	}

	{
		FakeCrashEvidenceStore store;
		store.next.present = false;
		store.next.reason = 99;
		BootHealth bootHealth(store, bootState, partitions, rebooter);
		bootHealth.captureCrashEvidence();
		require(!bootHealth.hasCrashEvidence(), "invalid/unreadable evidence treated as absent");
	}

	{
		FakeCrashEvidenceStore store;
		store.next.present = true;
		store.next.coredump = true;
		store.next.coredumpAddress = 0x3f6000;
		store.next.coredumpSize = 0x8000;
		BootHealth bootHealth(store, bootState, partitions, rebooter);
		bootHealth.captureCrashEvidence();
		require(bootHealth.hasCrashEvidence(), "coredump evidence reported");
		const auto& ev = bootHealth.crashEvidence();
		require(ev.coredump, "coredump flag preserved");
		require(ev.coredumpAddress == 0x3f6000, "coredump address preserved");
		require(ev.coredumpSize == 0x8000, "coredump size preserved");
		require(store.clearCount == 0, "capture does not clear store");
		bootHealth.clearCrashEvidence();
		require(store.clearCount == 1, "coredump clear delegates to store");
	}

	std::printf("PASS: boot health crash evidence interface reports store state\n");
	return 0;
}
