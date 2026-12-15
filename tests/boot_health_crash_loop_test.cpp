#include <boothealth.h>
#include <cstdio>
#include <cstdlib>

namespace
{
void require(bool condition, const char* message)
{
	if(!condition) {
		std::fprintf(stderr, "FAIL: %s\n", message);
		std::exit(1);
	}
}

class FakeBootStateStore : public IBootStateStore {
public:
	BootLoopState state{};
	unsigned loadCount = 0;
	unsigned saveCount = 0;
	BootLoopState lastSaved{};

	BootLoopState load() override
	{
		++loadCount;
		return state;
	}

	void save(const BootLoopState& s) override
	{
		++saveCount;
		lastSaved = s;
		state = s;
	}
};
}

int main()
{
	{
		FakeBootStateStore store;
		BootLoopGuard guard(store, 3, 2);
		auto d = guard.evaluate(false);
		require(d.action == BootLoopAction::Normal, "first unexpected boot below threshold is normal");
		require(d.state.bootCount == 1, "unexpected boot increments counter");
		require(d.state.switchCount == 0, "switch count unchanged");
		require(store.saveCount == 1, "state persisted");
	}

	{
		FakeBootStateStore store;
		store.state = {BootLoopGuard::Magic, 2, 0};
		BootLoopGuard guard(store, 3, 2);
		auto d = guard.evaluate(false);
		require(d.action == BootLoopAction::SwitchRom, "threshold triggers switch");
		require(d.observedBootCount == 3, "observed boot count is logged before reset");
		require(d.state.bootCount == 0, "boot count reset on switch");
		require(d.state.switchCount == 1, "switch count incremented");
	}

	{
		FakeBootStateStore store;
		store.state = {BootLoopGuard::Magic, 5, 2};
		BootLoopGuard guard(store, 3, 2);
		auto d = guard.evaluate(false);
		require(d.action == BootLoopAction::GiveUp, "switch budget exhausted gives up");
		require(d.state.bootCount == 0, "boot count cleared when giving up");
		require(d.state.switchCount == 2, "switch count preserved when giving up");
	}

	{
		FakeBootStateStore store;
		store.state = {BootLoopGuard::Magic, 2, 1};
		BootLoopGuard guard(store, 3, 2);
		auto d = guard.evaluate(true);
		require(d.action == BootLoopAction::Normal, "deliberate reboot does not switch");
		require(d.observedBootCount == 2, "deliberate reboot reports loaded count");
		require(d.state.bootCount == 2, "deliberate reboot does not increment counter");
		require(d.state.switchCount == 1, "deliberate reboot preserves switch count");
	}

	{
		FakeBootStateStore store;
		store.state = {0x12345678u, 9, 9};
		BootLoopGuard guard(store, 3, 2);
		auto d = guard.evaluate(false);
		require(d.reseeded, "bad magic reseeds state");
		require(d.state.magic == BootLoopGuard::Magic, "magic repaired");
		require(d.state.bootCount == 1, "reseed then count unexpected boot");
		require(d.state.switchCount == 0, "reseed clears switch count");
	}

	{
		FakeBootStateStore store;
		store.state = {BootLoopGuard::Magic, 2, 1};
		BootLoopGuard guard(store, 3, 2);
		guard.markHealthy();
		require(store.saveCount == 1, "healthy mark persists state");
		require(store.state.magic == BootLoopGuard::Magic, "healthy mark keeps magic");
		require(store.state.bootCount == 0, "healthy mark clears boot count");
		require(store.state.switchCount == 0, "healthy mark clears switch count");
	}

	std::printf("PASS: boot loop guard evaluates crash-loop decisions\n");
	return 0;
}
