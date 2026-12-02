export function bounded(operation, label, ms = 3500) {
  let timer;
  return Promise.race([
    operation,
    new Promise((_, reject) => { timer = setTimeout(() => reject(Error(label)), ms); })
  ]).finally(() => clearTimeout(timer));
}

// Called between cases. A responsive renderer is healthy even if the product
// itself reports busy or offline. Keep the logical endpoint for the next case.
export async function recoverPage(client, reopen, record, timeout = 3500) {
  try {
    await bounded(client.page.evaluate(() => true), `${client.name} 页面没有在时限内回应`, timeout);
  } catch (error) {
    const event = {at: new Date().toISOString(), endpoint: client.name, reason: error.message.split('\n')[0]};
    try {
      await bounded(client.context.close(), `${client.name} 旧会话未在时限内关闭`, 6000);
      await bounded(reopen(client), `${client.name} 新会话未在时限内就绪`, 25000);
      event.recovered = true;
    } catch (recoveryError) {
      event.recovered = false;
      event.recoveryError = recoveryError.message.split('\n')[0];
      throw recoveryError;
    } finally {
      await record(event);
    }
  }
}
