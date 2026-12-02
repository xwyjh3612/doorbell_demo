#include <cassert>
#include "turn_channel_renewal.h"

int main()
{
    TurnChannelRenewal renewal;
    renewal.sent(0);
    assert(!renewal.retry_due(500)); // Initial binding is owned by the agent.
    renewal.response(true);

    // Recreate a channel whose single refresh at 540 s is lost. Without the
    // retry it expires at 600 s although the TURN allocation is still live.
    constexpr uint32_t refresh = 540000, lifetime = 600000;
    uint32_t expires = lifetime;
    renewal.sent(refresh);
    assert(!renewal.retry_due(refresh + 499));
    assert(renewal.retry_due(refresh + 500));
    expires = refresh + 500 + lifetime;
    renewal.response(true);
    assert(!renewal.retry_due(refresh + 1500));
    assert(expires > lifetime + 30000);

    // Lost first send and first retry still get at most two retries.
    renewal.sent(refresh);
    assert(renewal.retry_due(refresh + 500));
    assert(!renewal.retry_due(refresh + 1499));
    assert(renewal.retry_due(refresh + 1500));
    assert(!renewal.retry_due(refresh + 2999));
    renewal.sent(refresh);
    assert(!renewal.retry_due(refresh + 3000));

    // An error response leaves nonce/authentication handling with the agent.
    renewal.sent(UINT32_MAX - 249);
    assert(renewal.retry_due(250));
    renewal.response(false);
    assert(!renewal.retry_due(1250));
}
