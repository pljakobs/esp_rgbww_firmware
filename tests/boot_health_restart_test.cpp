#include <BootHealth/BootHealth.h>
#include "boot_health_test_support.h"

using namespace boothealth;

namespace
{
class FakeCrashStore final : public ICrashEvidenceStore
{
public:
	CrashEvidence read() override
	{
		return {};
	}
	void clear() override
	{
	}
};

class FakeBootStateStore final : public IBootStateStore
{
public:
	BootLoopState state{BootLoopGuard::Magic, 2, 0};
	unsigned saveCount = 0;

	BootLoopState load() override
	{
		return state;
	}
	void save(const BootLoopState& value) override
	{
		state = value;
		++saveCount;
	}
};

class FakePartitionSelector final : public IBootPartitionSelector
{
public:
	BootPartition currentValue = makeBootPartition("rom0", 0x2000);
	BootPartition nextValue = makeBootPartition("rom1", 0x102000);
	BootPartition selected{};
	unsigned selectCount = 0;
	bool fail = false;

	BootPartition current() const override
	{
		return currentValue;
	}
	BootPartition next() const override
	{
		return nextValue;
	}
	bool selectNext(const BootPartition& partition) override
	{
		++selectCount;
		if(fail) {
			return false;
		}
		selected = partition;
		return true;
	}
};

class FakeRebooter final : public IRebooter
{
public:
	unsigned callCount = 0;
	uint32_t delayMs = 0;

	void restart(uint32_t delay) override
	{
		++callCount;
		delayMs = delay;
	}
};

} // namespace

int main()
{
	{
		auto a = makeBootPartition("rom1", 0x102000);
		auto b = makeBootPartition("rom1", 0x102000);
		require(a.valid && a.address == 0x102000, "partition value is populated");
		require(a == b, "partition equality covers name and address");
		b.address = 0x300000;
		require(a != b, "partition address participates in equality");
		require(BootPartition{} != a, "invalid partition is not equal");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		require(health.currentPartition() == partitions.currentValue, "current partition comes from adapter");
		require(health.nextPartition() == partitions.nextValue, "next partition comes from adapter");

		require(health.requestRestart(RestartReason::UserRequest, 250) == RestartResult::Accepted,
				"user restart accepted");
		require(rebooter.callCount == 1, "user restart reaches rebooter once");
		require(rebooter.delayMs == 250, "restart delay preserved");
		require(partitions.selectCount == 0, "user restart does not switch partitions");
		require(state.state.bootCount == 2, "deliberate restart preserves boot count");
		require(state.state.switchCount == 0, "deliberate restart preserves switch count");
		require(state.saveCount == 1, "deliberate restart persists boot state");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		const auto decision = health.evaluateBoot(false);
		require(decision.action == BootLoopAction::SwitchPartition, "threshold requests partition switch");
		require(state.state.switchCount == 1, "switch decision persisted");

		require(health.requestRestart(RestartReason::PartitionSwitch, 100) == RestartResult::Accepted,
				"partition switch restart accepted");
		require(partitions.selectCount == 1, "partition switch selects next partition once");
		require(partitions.selected == partitions.nextValue, "selected partition is next partition");
		require(rebooter.callCount == 1, "partition switch reboots once");
		require(rebooter.delayMs == 100, "partition switch delay preserved");
		require(state.state.switchCount == 1, "successful switch accounting retained");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		partitions.fail = true;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		(void)health.evaluateBoot(false);
		require(health.requestRestart(RestartReason::PartitionSwitch) == RestartResult::PartitionSelectFailed,
				"failed partition selection reported");
		require(rebooter.callCount == 0, "failed partition selection does not reboot");
		require(state.state.switchCount == 0, "failed partition selection rolls back accounting");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		state.state.switchCount = 1;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		partitions.fail = true;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		require(health.requestRestart(RestartReason::PartitionSwitch) == RestartResult::PartitionSelectFailed,
				"failed selection without pending decision is reported");
		require(rebooter.callCount == 0, "failed selection without pending decision does not reboot");
		require(state.state.switchCount == 1, "failed selection without pending decision preserves accounting");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		(void)health.evaluateBoot(false);
		require(health.requestRestart(RestartReason::PartitionSwitch) == RestartResult::Accepted,
				"first partition switch after decision accepted");
		require(state.state.switchCount == 1, "successful switch retains accounting");

		partitions.fail = true;
		require(health.requestRestart(RestartReason::PartitionSwitch) == RestartResult::PartitionSelectFailed,
				"second partition switch reports failure");
		require(state.state.switchCount == 1, "consumed switch decision is not rolled back twice");
		require(rebooter.callCount == 1, "failed second selection does not reboot again");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		require(health.requestRestart(RestartReason::OtaComplete) == RestartResult::Accepted, "OTA restart accepted");
		require(partitions.selectCount == 0, "OTA workflow owns partition selection");
		require(rebooter.callCount == 1, "OTA restart uses injected rebooter");
	}

	{
		FakeCrashStore crashes;
		FakeBootStateStore state;
		state.state.bootCount = 4;
		state.state.switchCount = 1;
		FakePartitionSelector partitions;
		FakeRebooter rebooter;
		BootHealth health(crashes, state, partitions, rebooter, BootHealthConfig{3, 2, BootLoopGuard::Magic});

		health.markHealthy();
		require(state.state.bootCount == 0, "healthy mark clears boot count");
		require(state.state.switchCount == 0, "healthy mark clears switch count");
	}

	std::printf("PASS: BootHealth restart policy\n");
	return 0;
}
