import { diskKey, openOverlay } from "./persistent.mjs";
import { snapshotDisk } from "./disk.mjs";

const validId = (id) => typeof id === "string" && /^[a-f0-9]{64}$/.test(id);
async function digest(bytes) {
  return Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256", bytes)), (b) =>
    b.toString(16).padStart(2, "0"),
  ).join("");
}

async function loadDisks(site, ids, { signal, progress }) {
  const disks = new Map();
  const packs = new Map();
  const lengths = new Map();
  const chunkSize = 256 * 1024;
  await Promise.all(
    [...new Set(ids)].map(async (id) => {
      if (!validId(id)) throw Error("Invalid release disk ID");
      const [response, index] = await Promise.all(
        [".json", ".packs.json"].map((suffix) => fetch(new URL("disks/" + id + suffix, site), { signal })),
      );
      if (!response.ok || !index.ok) throw Error("Missing published disk " + id);
      const bytes = await response.arrayBuffer();
      if ((await digest(bytes)) !== id) throw Error("Published disk descriptor failed verification");
      const disk = JSON.parse(new TextDecoder().decode(bytes));
      if (!Number.isSafeInteger(disk.size) || disk.size <= 0 || disk.chunkSize !== chunkSize || !disk.chunks)
        throw Error("Invalid disk descriptor");
      for (const [pos, hash] of Object.entries(disk.chunks)) {
        const offset = Number(pos) * chunkSize;
        if (!validId(hash) || !Number.isSafeInteger(offset) || offset < 0 || offset >= disk.size)
          throw Error("Invalid disk chunk");
        lengths.set(hash, Math.min(chunkSize, disk.size - offset));
      }
      for (const pack of await index.json()) {
        if (
          !validId(pack.key) ||
          !Number.isSafeInteger(pack.bytes) ||
          pack.bytes <= 0 ||
          !Array.isArray(pack.members) ||
          !pack.members.every((h) => lengths.has(h))
        )
          throw Error("Invalid disk download index");
        packs.set(pack.key, pack);
      }
      disks.set(id, disk);
    }),
  );

  const data = new Map();
  const queue = [...packs.values()];
  const total = queue.reduce((n, pack) => n + pack.bytes, 0);
  let loaded = 0;
  progress(loaded, total);
  let percent = 0;
  async function download() {
    while (queue.length) {
      const { key, bytes, members } = queue.shift();
      const response = await fetch(new URL("objects/" + key, site), { signal });
      if (!response.ok) throw Error("Failed to download disk data (" + response.status + ")");
      const packed = new Uint8Array(bytes);
      let at = 0;
      const reader = response.body.getReader();
      for (;;) {
        const { value: part, done } = await reader.read();
        if (done) break;
        packed.set(part, at);
        at += part.length;
        loaded += part.length;
        const next = Math.floor((100 * loaded) / total);
        if (next !== percent) {
          percent = next;
          progress(loaded, total);
        }
      }
      if (at !== bytes || (await digest(packed)) !== key) throw Error("Invalid disk download");
      const stream = new Blob([packed]).stream().pipeThrough(new DecompressionStream("gzip"));
      const unpacked = new Uint8Array(await new Response(stream).arrayBuffer());
      at = 0;
      for (const hash of members) {
        const chunk = unpacked.subarray(at, at + lengths.get(hash));
        if ((await digest(chunk)) !== hash) throw Error("Disk chunk failed verification");
        data.set(hash, chunk);
        at += chunk.length;
      }
      if (at !== unpacked.length) throw Error("Invalid disk bundle");
    }
  }
  await Promise.all(Array.from({ length: Math.min(queue.length, 6) }, download));
  if (data.size !== lengths.size) throw Error("Incomplete disk download");
  return ids.map((id) => {
    const { size, chunks } = disks.get(id);
    const blocks = new Map(Object.entries(chunks).map(([i, hash]) => [Number(i), data.get(hash)]));
    return {
      size,
      read(off, dest) {
        if (off < 0n || off + BigInt(dest.length) > BigInt(size)) return 0;
        for (let done = 0; done < dest.length;) {
          const pos = Number(off) + done;
          const offset = pos % chunkSize;
          const n = Math.min(dest.length - done, chunkSize - offset);
          const block = blocks.get(Math.floor(pos / chunkSize));
          if (block) dest.set(block.subarray(offset, offset + n), done);
          else dest.fill(0, done, done + n);
          done += n;
        }
        return dest.length;
      },
    };
  });
}

export async function mergeVolumes(module, old, incoming, local) {
  let memory, failure;
  const disks = [old.read, incoming.read, local.readDisk];
  const { instance } = await WebAssembly.instantiate(module, {
    storage: {
      now: () => Math.floor(Date.now() / 1000),
      read: (id, off, ptr, len) => disks[id](off, new Uint8Array(memory.buffer, ptr >>> 0, len)) === len,
      write: (id, off, ptr, len) =>
        id === 2 && local.writeDisk(off, new Uint8Array(memory.buffer, ptr >>> 0, len)) === len,
      message: (ptr, len) => {
        failure = new TextDecoder().decode(new Uint8Array(memory.buffer, ptr >>> 0, len));
        console.info("[spore:update]", failure);
      },
    },
  });
  memory = instance.exports.memory;
  if (!instance.exports.upgrade()) throw Error(failure || "Filesystem upgrade failed");
}

async function select(channel, state) {
  const file = await channel.getFileHandle("current.json", { create: true });
  const out = await file.createWritable();
  try {
    await out.write(JSON.stringify(state));
    await out.close();
  } catch (error) {
    await out.abort().catch(() => {});
    throw error;
  }
}

async function install(site, release, key, options) {
  const root = await navigator.storage.getDirectory();
  const channel = await root.getDirectoryHandle(key, { create: true });
  let state;
  try {
    const file = await channel.getFileHandle("current.json");
    const text = await (await file.getFile()).text();
    if (text) state = JSON.parse(text);
  } catch (error) {
    if (error.name !== "NotFoundError") throw error;
  }
  if (!state) {
    const [latest] = await loadDisks(site, [release.disk], options);
    const folder = await diskKey(
      { name: new URL("root.ext2", site).href, size: latest.size, lastModified: release.modified },
      latest.read,
    );
    const media = await openOverlay(folder, latest.size, latest.read, options);
    try {
      await select(channel, { folder, backing: release.disk, applied: release.disk });
      return media;
    } catch (error) {
      media.close();
      throw error;
    }
  }
  const slots = [key + "-a", key + "-b"];
  if (
    !validId(state.applied) ||
    !validId(state.backing) ||
    !(slots.includes(state.folder) || /^spore-[a-f0-9]{64}$/.test(state.folder))
  )
    throw Error("Invalid saved installation");
  if (state.applied === release.disk && !options.resetDisk) {
    const [base] = await loadDisks(site, [state.backing], options);
    return openOverlay(state.folder, base.size, base.read, options);
  }
  const [latest, base = latest, old] = await loadDisks(
    site,
    options.resetDisk ? [release.disk] : [release.disk, state.backing, state.applied],
    options,
  );
  const folder = slots.find((slot) => slot !== state.folder);
  // An interrupted copy can only occupy the inactive slot.
  try {
    await root.removeEntry(folder, { recursive: true });
  } catch (error) {
    if (error.name !== "NotFoundError") throw error;
  }
  let local,
    previous,
    committed = false;
  try {
    if (!options.resetDisk) {
      if (base.size !== latest.size)
        throw Error("Cannot merge disks with different capacities. Your saved installation was retained.");
      options.notice("Updating installed files…");
      previous = await openOverlay(state.folder, base.size, base.read, options);
      const target = await root.getDirectoryHandle(folder, { create: true });
      await previous.copyTo(target);
    }
    local = await openOverlay(folder, base.size, base.read, options);
    if (!options.resetDisk) {
      const response = await fetch(new URL("./upgrade.wasm", import.meta.url));
      if (!response.ok) throw Error("Cannot load the filesystem updater");
      await mergeVolumes(await response.arrayBuffer(), old, latest, local);
      local.flushDisk();
    }
    options.signal.throwIfAborted();
    await select(channel, {
      folder,
      backing: options.resetDisk ? release.disk : state.backing,
      applied: release.disk,
    });
    committed = true;
    previous?.close();
    previous = null;
    await root
      .removeEntry(state.folder, { recursive: true })
      .catch((error) => console.warn("[spore:update] Previous disk retained", error));
    return local;
  } finally {
    previous?.close();
    if (!committed) {
      local?.close();
      await root.removeEntry(folder, { recursive: true }).catch(() => {});
    }
  }
}

export async function releaseDisk(site, release, persist, options) {
  if (!persist) {
    const [latest] = await loadDisks(site, [release.disk], options);
    return snapshotDisk(latest.size, latest.read);
  }
  const key = "spore-site-" + (await digest(new TextEncoder().encode(site)));
  const opened = Promise.withResolvers();
  const closed = Promise.withResolvers();
  const notice = setTimeout(() => options.notice("Waiting for the other tab to close…"), 1000);
  navigator.locks
    .request(key, { signal: options.signal }, async () => {
      clearTimeout(notice);
      const current = await fetch(new URL("release.json", site), {
        cache: "no-store",
        signal: options.signal,
      });
      if (!current.ok) throw Error("Cannot check the active release");
      if ((await current.json()).id !== release.id)
        throw new DOMException("A newer release is available", "ReleaseChanged");
      const media = await install(site, release, key, options);
      opened.resolve({
        ...media,
        close() {
          try {
            media.close();
          } finally {
            closed.resolve();
          }
        },
      });
      await closed.promise;
    })
    .catch(opened.reject);
  try {
    return await opened.promise;
  } finally {
    clearTimeout(notice);
  }
}
