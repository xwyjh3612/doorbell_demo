// Media preparation happens before an outbound offer reaches the WebSocket.
// Give those two stages separate clocks and preserve the browser's own error.
export async function waitForBrowserOffer(readStatus, sentOffer, wait, endpoint) {
  await wait(async () => {
    if (sentOffer()) return true;
    const status = await readStatus();
    if (sentOffer()) return true;
    if (status.startsWith('呼叫失败：')) throw Error(status);
    return false;
  }, `${endpoint} 未在时限内发出来电 offer`, 20000);
}
