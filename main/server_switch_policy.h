#pragma once

#include <cstdint>

// Policy only. The network worker owns addresses, authentication, timers and
// NVS. Call with monotonic milliseconds and count only completed probes.
class VoiceServerSwitchPolicy {
public:
    enum class Target { Active, Candidate, Previous };
    enum class Outcome { Failed, Verified, Saved, SaveFailed };
    enum class Result { Ignored, Retry, RolledBack, SaveCandidate, Online, StorageError };
    struct Probe { uint32_t ticket; Target target; };

    explicit VoiceServerSwitchPolicy(bool has_previous = false) : has_previous_(has_previous) {}

    bool stage_candidate(bool call_busy) {
        if (call_busy || pending_ || target_ == Target::Candidate) return false;
        candidate_failures_ = 0;
        target_ = Target::Candidate;
        retry_not_before_ms_ = 0;
        return true;
    }

    Probe begin_probe(uint64_t now_ms, bool call_busy) {
        if (call_busy || pending_ || now_ms < retry_not_before_ms_) return {0, target_};
        if (++ticket_ == 0) ++ticket_;
        pending_ = true;
        waiting_for_save_ = false;
        return {ticket_, target_};
    }

    Result finish_probe(uint64_t now_ms, uint32_t ticket, Outcome outcome, uint32_t jitter_sample = 0) {
        if (!pending_ || ticket != ticket_) return Result::Ignored;
        if (waiting_for_save_) {
            if (outcome != Outcome::Saved && outcome != Outcome::SaveFailed) return Result::Ignored;
            pending_ = waiting_for_save_ = false;
            if (outcome == Outcome::Saved) {
                has_previous_ = true;
                target_ = Target::Active;
                return online();
            }
            target_ = Target::Active;
            return Result::StorageError;
        }
        if (outcome == Outcome::Saved || outcome == Outcome::SaveFailed) return Result::Ignored;
        if (outcome == Outcome::Verified && target_ == Target::Candidate) {
            waiting_for_save_ = true;
            return Result::SaveCandidate;
        }
        pending_ = false;
        if (outcome == Outcome::Verified) return online();

        if (failures_ < 10) ++failures_;
        if (failures_ == 10) recovery_requested_ = true;
        if (target_ == Target::Candidate && ++candidate_failures_ == 3) {
            target_ = Target::Active;
            retry_not_before_ms_ = now_ms;
            return Result::RolledBack;
        }
        if (has_previous_ && target_ != Target::Candidate)
            target_ = target_ == Target::Active ? Target::Previous : Target::Active;
        const uint32_t limit_ms = retry_limit_ms(failures_);
        retry_not_before_ms_ = now_ms + limit_ms - jitter_sample % (limit_ms / 10 + 1);
        return Result::Retry;
    }

    bool request_local_recovery(bool call_busy) {
        if (call_busy) return false;
        recovery_requested_ = true;
        return true;
    }

    bool recovery_requested() const { return recovery_requested_; }
    unsigned consecutive_failures() const { return failures_; }
    uint64_t retry_not_before_ms() const { return retry_not_before_ms_; }

private:
    static uint32_t retry_limit_ms(unsigned failures) {
        constexpr uint32_t limits_ms[] = {5000, 10000, 20000, 40000, 60000, 120000, 240000, 300000};
        return limits_ms[failures < 8 ? failures - 1 : 7];
    }

    Result online() {
        failures_ = candidate_failures_ = 0;
        retry_not_before_ms_ = 0;
        recovery_requested_ = false;
        return Result::Online;
    }

    Target target_ = Target::Active;
    uint64_t retry_not_before_ms_ = 0;
    uint32_t ticket_ = 0;
    unsigned failures_ = 0;
    unsigned candidate_failures_ = 0;
    bool has_previous_;
    bool pending_ = false;
    bool waiting_for_save_ = false;
    bool recovery_requested_ = false;
};
