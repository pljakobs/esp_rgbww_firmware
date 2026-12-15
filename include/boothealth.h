#pragma once

#include <cstdint>
#include <cstddef>

struct CrashEvidence {
    bool present = false;
    bool stackOverflow = false;
    uint32_t reason = 0;
    uint32_t exccause = 0;
    uint32_t epc1 = 0;
    uint32_t epc2 = 0;
    uint32_t epc3 = 0;
    uint32_t excvaddr = 0;
    uint32_t depc = 0;
    uint32_t stackBase = 0;
    uint32_t stackCount = 0;
    static constexpr size_t MaxStackWords = 53;
    uint32_t stackWords[MaxStackWords]{};
};

class ICrashEvidenceStore {
public:
    virtual ~ICrashEvidenceStore() = default;
    virtual CrashEvidence read() = 0;
    virtual void clear() {}
};

class NullCrashEvidenceStore : public ICrashEvidenceStore {
public:
    CrashEvidence read() override { return {}; }
};

struct BootLoopState {
    uint32_t magic = 0;
    uint16_t bootCount = 0;
    uint16_t switchCount = 0;
};

enum class BootLoopAction : uint8_t {
    Normal,
    SwitchRom,
    GiveUp,
};

struct BootLoopDecision {
    BootLoopAction action = BootLoopAction::Normal;
    BootLoopState state{};
    uint16_t observedBootCount = 0;
    bool reseeded = false;
};

class IBootStateStore {
public:
    virtual ~IBootStateStore() = default;
    virtual BootLoopState load() = 0;
    virtual void save(const BootLoopState& state) = 0;
};

class NullBootStateStore : public IBootStateStore {
public:
    BootLoopState load() override { return {}; }
    void save(const BootLoopState&) override {}
};

class BootLoopGuard {
public:
    static constexpr uint32_t Magic = 0xC1A5107Du;

    BootLoopGuard(IBootStateStore& store, uint16_t threshold, uint16_t maxSwitches)
        : store_(store), threshold_(threshold), maxSwitches_(maxSwitches) {}

    BootLoopDecision evaluate(bool deliberateReboot)
    {
        BootLoopDecision d{};
        d.state = store_.load();
        if(d.state.magic != Magic) {
            d.state.magic = Magic;
            d.state.bootCount = 0;
            d.state.switchCount = 0;
            d.reseeded = true;
        }
        d.observedBootCount = d.state.bootCount;

        if(deliberateReboot) {
            store_.save(d.state);
            d.action = BootLoopAction::Normal;
            return d;
        }

        if(d.state.bootCount < 0xFFFF) {
            d.state.bootCount++;
        }
        d.observedBootCount = d.state.bootCount;

        if(d.state.bootCount < threshold_) {
            d.action = BootLoopAction::Normal;
        } else if(d.state.switchCount >= maxSwitches_) {
            d.state.bootCount = 0;
            d.action = BootLoopAction::GiveUp;
        } else {
            d.state.switchCount++;
            d.state.bootCount = 0;
            d.action = BootLoopAction::SwitchRom;
        }

        store_.save(d.state);
        return d;
    }

    void markHealthy()
    {
        BootLoopState state = store_.load();
        state.magic = Magic;
        state.bootCount = 0;
        state.switchCount = 0;
        store_.save(state);
    }

private:
    IBootStateStore& store_;
    uint16_t threshold_;
    uint16_t maxSwitches_;
};

class BootHealth {
public:
    explicit BootHealth(ICrashEvidenceStore& store) : store_(store) {}

    void captureCrashEvidence() { evidence_ = store_.read(); }
    const CrashEvidence& crashEvidence() const { return evidence_; }
    bool hasCrashEvidence() const { return evidence_.present; }
    void clearCrashEvidence() { store_.clear(); }

private:
    ICrashEvidenceStore& store_;
    CrashEvidence evidence_{};
};
