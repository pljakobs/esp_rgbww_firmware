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
