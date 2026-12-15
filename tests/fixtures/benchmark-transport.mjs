import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

// The SDK waits for "drain" after a full write. Keep a single writer on
// that pipe, without waiting for an RPC response before sending the next.
export class BenchmarkTransport extends StdioClientTransport {
  #writable = Promise.resolve();

  send(message, options) {
    const sent = this.#writable.then(() => super.send(message, options));
    this.#writable = sent.catch(() => {});
    return sent;
  }
}
