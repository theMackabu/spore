import { connect } from "cloudflare:sockets";
import { webHosts } from "../tools/wasm/hosts.mjs";

const hosts = new Set(webHosts);
const origins = new Set(["https://spore.mack.pet", "https://spore.themackabu.dev"]);

// Wisp v1. Give each stream one packet of credit until its write completes.
function packet(type, id, payload) {
  const bytes = new Uint8Array(5 + payload.length);
  bytes[0] = type;
  new DataView(bytes.buffer).setUint32(1, id, true);
  bytes.set(payload, 5);
  return bytes;
}

function relay(ws) {
  const streams = new Map();
  let connections = 0;
  let budget = 64 * 1024 * 1024;
  const send = (type, id, payload) => {
    if (ws.readyState === WebSocket.OPEN) ws.send(packet(type, id, payload));
  };
  function close(id, reason) {
    const stream = streams.get(id);
    if (!stream) return;
    streams.delete(id);
    stream.socket.close().catch(() => {});
    if (reason) send(4, id, [reason]);
  }
  function stop() {
    for (const id of streams.keys()) close(id);
    if (ws.readyState === WebSocket.OPEN) ws.close(1008, "Session limit reached");
  }
  async function forward(id, stream) {
    try {
      await stream.socket.opened;
      for await (const data of stream.socket.readable) {
        if (streams.get(id) !== stream) return;
        if ((budget -= data.length) < 0) return stop();
        for (let i = 0; i < data.length; i += 65536) send(2, id, data.subarray(i, i + 65536));
      }
      if (streams.get(id) === stream) close(id, 2);
    } catch {
      if (streams.get(id) === stream) close(id, 3);
    }
  }
  ws.binaryType = "arraybuffer";
  ws.accept();
  ws.addEventListener("close", stop);
  ws.addEventListener("error", stop);
  ws.addEventListener("message", ({ data }) => {
    if (!(data instanceof ArrayBuffer) || data.byteLength < 5 || data.byteLength > 65541) return stop();
    if ((budget -= data.byteLength) < 0) return stop();
    const view = new DataView(data);
    const type = view.getUint8(0);
    const id = view.getUint32(1, true);
    if (!id) return stop();
    if (type === 4) return close(id);
    const stream = streams.get(id);
    if (type === 1) {
      if (stream || data.byteLength < 9 || data.byteLength > 261) return stop();
      const hostname = new TextDecoder().decode(new Uint8Array(data, 8)).toLowerCase();
      if (view.getUint8(5) !== 1 || view.getUint16(6, true) !== 443 || !hosts.has(hostname))
        return send(4, id, [0x48]);
      if (streams.size >= 4 || ++connections > 64) return send(4, id, [0x49]);
      try {
        const socket = connect({ hostname, port: 443 });
        socket.closed.catch(() => {});
        const active = { socket, writer: socket.writable.getWriter(), writing: false };
        streams.set(id, active);
        forward(id, active);
      } catch {
        send(4, id, [3]);
      }
    } else if (type === 2 && stream) {
      if (stream.writing) return close(id, 0x49);
      stream.writing = true;
      stream.writer.write(new Uint8Array(data, 5)).then(
        () => {
          if (streams.get(id) !== stream) return;
          stream.writing = false;
          send(3, id, [1, 0, 0, 0]);
        },
        () => {
          if (streams.get(id) === stream) close(id, 3);
        },
      );
    }
  });
  send(3, 0, [1, 0, 0, 0]);
}

// HTTP package downloads can use fetch even when the remote site is on Cloudflare.
// Never forward browser credentials, follow a redirect, or serve upstream HTML as our own.
async function download(request, url) {
  const match = /^\/net\/http\/([^/]+)(\/.*)$/.exec(url.pathname);
  if (!match || !hosts.has(match[1]) || !["GET", "HEAD"].includes(request.method))
    return new Response("Forbidden", { status: 403 });
  const target = new URL("https://" + match[1]);
  target.pathname = match[2];
  target.search = url.search;
  const headers = new Headers();
  if (request.headers.has("Range")) headers.set("Range", request.headers.get("Range"));
  const res = await fetch(target, { headers, method: request.method, redirect: "manual" });
  const output = new Headers({
    "Content-Type": "application/octet-stream",
    "X-Content-Type-Options": "nosniff",
    "Content-Security-Policy": "default-src 'none'; sandbox",
    "Cross-Origin-Resource-Policy": "same-origin",
  });
  for (const key of ["Content-Range", "Accept-Ranges", "Last-Modified", "ETag"]) {
    if (res.headers.has(key)) output.set(key, res.headers.get(key));
  }
  if (res.status >= 300 && res.status < 400) return new Response("Redirect refused", { status: 502 });
  return new Response(res.body, { status: res.status, headers: output });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/net" || url.pathname.startsWith("/net/")) {
      const local = ["127.0.0.1", "localhost"].includes(url.hostname);
      if (!local && !origins.has(url.origin)) return new Response("Forbidden", { status: 403 });
      if (url.pathname !== "/net") {
        if (request.headers.get("Sec-Fetch-Site") !== "same-origin")
          return new Response("Forbidden", { status: 403 });
        return download(request, url);
      }
      if (request.headers.get("Origin") !== url.origin || request.headers.get("Upgrade") !== "websocket")
        return new Response("Forbidden", { status: 403 });
      const [client, server] = Object.values(new WebSocketPair());
      relay(server);
      return new Response(null, { status: 101, webSocket: client });
    }
    return env.ASSETS.fetch(request);
  },
};
