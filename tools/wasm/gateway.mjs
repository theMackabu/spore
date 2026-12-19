// Only the MIT JavaScript network stack is used here. Spore supplies the guest kernel and NIC.
import { webHosts } from "./hosts.mjs";
import { NetStack, fetchRoutes, wispBackend } from "./network/core.mjs";

export function browserNetwork() {
  const url = new URL("/net", location.href);
  const routes = Object.fromEntries(webHosts.map((host) => [host, url.href + "/http/" + host]));
  url.protocol = url.protocol === "https:" ? "wss:" : "ws:";
  const log = (message) => console.debug("[spore]", message);
  // fetchRoutes assigns virtual IPv4 addresses to configured hosts. All other
  // names should fail DNS instead of resolving to unreachable placeholders.
  const wisp = wispBackend(url.href, { log, lookup: async () => [] });
  const backend = fetchRoutes(wisp, routes, { log });
  const stack = new NetStack({ backend, log });
  const frames = [];
  let wake;
  stack.attach({
    receiveFrame(frame) {
      if (frames.length < 256) frames.push(frame);
      wake?.();
    },
  });
  return {
    pending: () => frames.length > 0,
    receive: () => frames.shift(),
    send(frame) {
      stack.send(frame);
      return true;
    },
    waitForFrame(delay) {
      if (frames.length) return;
      return new Promise((resolve) => {
        const timer = setTimeout(resolve, delay);
        wake = () => {
          clearTimeout(timer);
          resolve();
        };
      }).finally(() => {
        wake = undefined;
      });
    },
    close() {
      stack.close();
      backend.close();
    },
  };
}
