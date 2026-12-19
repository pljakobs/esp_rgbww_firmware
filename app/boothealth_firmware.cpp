#include <boothealth_firmware.h>

#include <application.h>

#include <Storage.h>

namespace
{
boothealth::CrashStoreConfig crashStoreConfig()
{
	boothealth::CrashStoreConfig config{};
	config.slot = CRASH_RTC_SLOT;
	config.magic = CRASH_RTC_MAGIC;
	config.overflowMagic = CRASH_RTC_MAGIC_OVERFLOW;
	return config;
}

boothealth::BootStateStoreConfig bootStateStoreConfig()
{
	boothealth::BootStateStoreConfig config{};
	config.slot = CRASHLOOP_RTC_SLOT;
	config.magic = CRASHLOOP_MAGIC;
	return config;
}

boothealth::BootHealthConfig bootHealthConfig()
{
	boothealth::BootHealthConfig config{};
	config.crashLoopThreshold = CRASHLOOP_THRESHOLD;
	config.maxPartitionSwitches = CRASHLOOP_MAX_SWITCHES;
	config.bootStateMagic = CRASHLOOP_MAGIC;
	return config;
}

boothealth::BootPartition fromStoragePartition(const Storage::Partition& partition)
{
	boothealth::BootPartition result{};
	if(!partition) {
		return result;
	}
	result.setName(String(partition.name()).c_str());
	result.address = static_cast<uint32_t>(partition.address());
	result.valid = true;
	return result;
}

// OTA still owns the concrete partition API. BootHealth only receives the
// current/next values and asks this adapter to select the next boot partition.
class FirmwareBootPartitionSelector final : public boothealth::IBootPartitionSelector
{
public:
	boothealth::BootPartition current() const override
	{
		return fromStoragePartition(app.ota.getCurrentBootPartition());
	}

	boothealth::BootPartition next() const override
	{
		return fromStoragePartition(app.ota.getNextBootPartition());
	}

	bool selectNext(const boothealth::BootPartition& partition) override
	{
		if(!partition.valid) {
			return false;
		}
		const auto target = Storage::findPartition(String(partition.name));
		if(!target || static_cast<uint32_t>(target.address()) != partition.address) {
			return false;
		}
		return app.ota.selectNextBootPartition(target);
	}
};

class FirmwareRebooter final : public boothealth::IRebooter
{
public:
	void restart(uint32_t delayMs) override
	{
		if(delayMs != 0) {
			System.restart(delayMs);
		} else {
			System.restart();
		}
	}
};

FirmwareBootPartitionSelector g_partitionSelector;
FirmwareRebooter g_rebooter;
boothealth::BootHealth g_bootHealth(boothealth::platformCrashEvidenceStore(crashStoreConfig()),
									boothealth::platformBootStateStore(bootStateStoreConfig()), g_partitionSelector,
									g_rebooter, bootHealthConfig());

} // namespace

boothealth::BootHealth& firmwareBootHealth()
{
	return g_bootHealth;
}
