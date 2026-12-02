#include "server_switch_policy.h"
#include <cassert>

using Policy = VoiceServerSwitchPolicy;
using Target = Policy::Target;
using Outcome = Policy::Outcome;
using Result = Policy::Result;

int main() {
    Policy policy;
    uint64_t now = 500;
    assert(!policy.stage_candidate(true) && !policy.begin_probe(now, true).ticket);
    assert(policy.stage_candidate(false));
    const uint32_t rollback_delays[] = {5000, 10000, 0, 40000, 60000, 120000, 240000, 300000, 300000, 300000};
    for (unsigned n = 1; n <= 10; ++n) {
        auto probe = policy.begin_probe(now, false);
        assert(probe.ticket && probe.target == (n <= 3 ? Target::Candidate : Target::Active));
        assert(!policy.begin_probe(now, false).ticket);
        now += 2000;  // Each probe takes time; the delay starts after it finishes.
        assert(policy.finish_probe(now, probe.ticket, Outcome::Failed) == (n == 3 ? Result::RolledBack : Result::Retry));
        assert(policy.finish_probe(now, probe.ticket, Outcome::Failed) == Result::Ignored);
        assert(policy.consecutive_failures() == n);
        assert(policy.recovery_requested() == (n == 10));
        assert(policy.retry_not_before_ms() == now + rollback_delays[n - 1]);
        if (rollback_delays[n - 1]) assert(!policy.begin_probe(now + rollback_delays[n - 1] - 1, false).ticket);
        now += rollback_delays[n - 1];
    }

    auto old = policy.begin_probe(now, false);
    assert(policy.finish_probe(now, old.ticket, Outcome::Verified) == Result::Online);
    assert(!policy.recovery_requested() && policy.consecutive_failures() == 0);
    assert(!policy.request_local_recovery(true) && policy.request_local_recovery(false));

    assert(policy.stage_candidate(false));
    auto candidate = policy.begin_probe(now, false);
    assert(policy.finish_probe(now, old.ticket, Outcome::Verified) == Result::Ignored);
    assert(policy.finish_probe(now, candidate.ticket, Outcome::Saved) == Result::Ignored);
    assert(policy.finish_probe(now, candidate.ticket, Outcome::Verified) == Result::SaveCandidate);
    assert(policy.recovery_requested());
    assert(policy.finish_probe(now, candidate.ticket, Outcome::SaveFailed) == Result::StorageError);
    assert(policy.recovery_requested());

    assert(policy.stage_candidate(false));
    candidate = policy.begin_probe(now, false);
    assert(policy.finish_probe(now, candidate.ticket, Outcome::Verified) == Result::SaveCandidate);
    assert(policy.finish_probe(now, candidate.ticket, Outcome::Saved) == Result::Online);
    assert(!policy.recovery_requested());

    // A prolonged outage keeps alternating confirmed addresses, with one total
    // probe per interval. Entropy at the low end of each interval bounds the rate.
    const uint32_t outage_delays[] = {5000, 10000, 20000, 40000, 60000, 120000, 240000};
    for (unsigned n = 1; n <= 24; ++n) {
        auto probe = policy.begin_probe(now, false);
        assert(probe.ticket && probe.target == (n % 2 ? Target::Active : Target::Previous));
        const uint32_t limit = n <= 7 ? outage_delays[n - 1] : 300000;
        assert(policy.finish_probe(now, probe.ticket, Outcome::Failed, limit / 10) == Result::Retry);
        assert(policy.recovery_requested() == (n >= 10));
        assert(policy.retry_not_before_ms() == now + limit * 9 / 10);
        now = policy.retry_not_before_ms();
        assert(!policy.begin_probe(now - 1, false).ticket);
        assert(!policy.begin_probe(now, true).ticket);
    }
    auto active = policy.begin_probe(now, false);
    assert(active.ticket && policy.finish_probe(now, active.ticket, Outcome::Failed) == Result::Retry);
    now += 300000;
    auto previous = policy.begin_probe(now, false);
    assert(previous.ticket && previous.target == Target::Previous);
    assert(policy.finish_probe(now, previous.ticket, Outcome::Verified) == Result::Online);
    assert(!policy.recovery_requested() && policy.retry_not_before_ms() == 0);
    auto next_outage = policy.begin_probe(now, false);
    assert(next_outage.ticket && policy.finish_probe(now, next_outage.ticket, Outcome::Failed) == Result::Retry);
    assert(policy.consecutive_failures() == 1 && policy.retry_not_before_ms() == now + 5000);
}
