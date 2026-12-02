#include <cassert>
#include "turn_channel_retry.h"

int main()
{
    TurnChannelRetry retry;
    // With an unanswered first ChannelBind, ICE can pass but the browser
    // never receives the device's DTLS reply. Recover the same transaction.
    retry.sent(0);
    assert(!retry.retry_due(499));
    assert(retry.retry_due(500));
    retry.response();
    assert(!retry.retry_due(1500));

    // A successful first send does not generate a retry.
    retry.sent(3000);
    retry.response();
    assert(!retry.retry_due(3500));

    // Recreate a channel whose single refresh at 540 s is lost. Without the
    // retry it expires at 600 s although the TURN allocation is still live.
    constexpr uint32_t refresh = 540000, lifetime = 600000;
    uint32_t expires = lifetime;
    retry.sent(refresh);
    assert(!retry.retry_due(refresh + 499));
    assert(retry.retry_due(refresh + 500));
    expires = refresh + 500 + lifetime;
    retry.response();
    assert(!retry.retry_due(refresh + 1500));
    assert(expires > lifetime + 30000);

    // Lost first send and first retry still get at most two retries.
    retry.sent(refresh);
    assert(retry.retry_due(refresh + 500));
    assert(!retry.retry_due(refresh + 1499));
    assert(retry.retry_due(refresh + 1500));
    assert(!retry.retry_due(refresh + 2999));
    retry.sent(refresh);
    assert(!retry.retry_due(refresh + 3000));

    // An error response leaves nonce/authentication handling with the agent.
    retry.sent(UINT32_MAX - 249);
    assert(retry.retry_due(250));
    retry.response();
    assert(!retry.retry_due(1250));
}
