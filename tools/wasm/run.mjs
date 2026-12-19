export class GuestBootError extends Error {
  constructor(code) {
    super(`guest boot error ${code}`);
    this.code = code;
  }
}

export class GuestSignal extends Error {
  constructor(signal, detail) {
    super(`guest signal ${signal}${detail ? " (" + detail + ")" : ""}`);
    this.signal = signal;
  }
}

const reboot = Symbol("reboot");

export async function run(kernel, elf, options = {}) {
  const module = kernel instanceof WebAssembly.Module ? kernel : await WebAssembly.compile(kernel);
  for (;;) {
    options.signal?.throwIfAborted();
    const result = await boot(module, elf, options);
    if (result !== reboot) return result;
    await new Promise((resolve) => setTimeout(resolve, 0));
  }
}

async function boot(
  module,
  elf,
  {
    args = [],
    argv0 = "/app/server",
    consoleUser,
    consoleExec,
    readDisk,
    readBoot,
    writeDisk,
    flushDisk,
    checkpointStorage = false,
    readStdin,
    readByte,
    winsize,
    network,
    write,
    kernelLog,
    onException,
    onEntry,
    guardBoot,
    memoryMiB = 64,
    cpuCount = 1,
    jit = true,
    onStats,
    stats = onStats ? {} : undefined,
    instructionLimit = 100_000_000,
    signal,
  } = {},
) {
  if (!Number.isInteger(memoryMiB) || memoryMiB < 16 || memoryMiB >= 2048) {
    throw new RangeError("Wasm guest RAM must be 16 through 2047 MiB");
  }
  if (!Number.isInteger(cpuCount) || cpuCount < 1 || cpuCount > 64)
    throw new RangeError("expected 1 through 64 guest CPUs");
  const system = elf === null;
  if (system && !readDisk) throw new Error("system boot requires a root disk");
  if (system && args.length && consoleExec === undefined) throw new Error("system arguments require exec");
  if (
    (!system && !(elf instanceof Uint8Array)) ||
    !Number.isSafeInteger(instructionLimit) ||
    instructionLimit < 1
  ) {
    throw new TypeError("expected ELF bytes and a positive instruction limit");
  }
  if (args.length >= 128 || [argv0, ...args].some((arg) => typeof arg !== "string" || arg.includes("\0"))) {
    throw new Error("expected at most 127 NUL-free guest arguments");
  }
  const bundled = !system && new TextDecoder().decode(elf.subarray(0, 8)) === "SPOREAP2";
  if (bundled && args.length) throw new Error("packaged applications already contain their arguments");
  let argv = new Uint8Array();
  if (consoleUser !== undefined) {
    if (!system || typeof consoleUser !== "string" || !/^(?!-)[A-Za-z0-9_.$-]{1,32}$/.test(consoleUser)) {
      throw new Error("invalid console user");
    }
    argv = new TextEncoder().encode(consoleUser);
  }
  if (consoleExec !== undefined) {
    if (!system || typeof consoleExec !== "string" || !consoleExec || consoleExec.includes("\0"))
      throw new Error("expected a console program for a full-system boot");
    // The optional username comes first. Init receives the remaining NUL-separated arguments.
    argv = new TextEncoder().encode([consoleUser ?? "", consoleExec, ...args].join("\0") + "\0");
    if (argv.length > 4096 || args.length > 126) throw new Error("console arguments too long");
  } else if (!bundled && !system) {
    argv = new TextEncoder().encode([argv0, ...args].map((arg) => arg + "\0").join(""));
  }
  const decoder = new TextDecoder();
  let guest;
  let tableBase;
  if (stats) Object.assign(stats, { compiledBlocks: 0, compileFailures: 0, compiledInstructions: 0 });
  const started = performance.now();
  let sampledAt = started;
  let retiredTotal = 0;
  let previousTotal = 0;
  function counters() {
    return {
      compiledInstructions: Number(guest.compiled_instructions()),
      jitLookups: Number(guest.jit_lookups()),
      jitRevalidations: Number(guest.jit_revalidations()),
      jitCheckedBytes: Number(guest.jit_checked_bytes()),
      jitEvictions: Number(guest.jit_evictions()),
      codePageInvalidations: Number(guest.code_writes()),
      mappingChanges: Number(guest.mapping_changes()),
      syscalls: Number(guest.syscall_count()),
    };
  }
  function sample(now) {
    if (!onStats) return;
    const interval = now - sampledAt;
    onStats({
      uptimeMs: Math.round(now - started),
      freeMemoryKiB: guest.free_memory_kib(),
      instructions: retiredTotal,
      instructionsPerSecond: interval > 0 ? Math.round((retiredTotal - previousTotal) * 1000 / interval) : 0,
      compiledBlocks: stats.compiledBlocks,
      compileFailures: stats.compileFailures,
      ...counters(),
    });
    previousTotal = retiredTotal;
    sampledAt = now;
  }
  const bytes = (ptr, len) => new Uint8Array(guest.memory.buffer, ptr >>> 0, len >>> 0);
  const stop = {};
  const pendingOutput = [];
  function publishOutput() {
    for (const [fd, chunk] of pendingOutput) write?.(fd, chunk);
    pendingOutput.length = 0;
  }
  let status;
  guest = (
    await WebAssembly.instantiate(module, {
      spore: {
        jit_compile(slot, slots, ptr, len) {
          try {
            const code = new WebAssembly.Module(bytes(ptr, len));
            const fn = new WebAssembly.Instance(code, { spore: { memory: guest.memory, umulh: guest.umulh } }).exports.run;
            const table = guest.__indirect_function_table;
            tableBase ??= table.grow(slots);
            table.set(tableBase + slot, fn);
            if (stats) ++stats.compiledBlocks;
            return tableBase + slot;
          } catch (e) {
            if (e instanceof WebAssembly.CompileError) {
              if (stats) ++stats.compileFailures;
              return 0;
            }
            throw e;
          }
        },
        net_send(ptr, len) {
          return network?.send(bytes(ptr, len).slice()) ? 1 : 0;
        },
        net_recv(ptr, len) {
          const frame = network?.receive();
          if (!frame || frame.length > len) return 0;
          bytes(ptr, frame.length).set(frame);
          return frame.length;
        },
        exception(pc, ptr, len) {
          onException?.(pc, decoder.decode(bytes(ptr, len)));
        },
        winsize() {
          const { rows = 24, cols = 80 } = winsize?.() ?? {};
          return ((rows & 0xffff) << 16) | (cols & 0xffff);
        },
        stdin_read(ptr, len) {
          return readStdin?.(bytes(ptr, len)) ?? -1;
        },
        serial_read() {
          return readByte?.() ?? -1;
        },
        disk_flush() {
          try {
            flushDisk?.();
            return 1;
          } catch {
            return 0;
          }
        },
        disk_write(offset, ptr, len) {
          return writeDisk?.(offset, bytes(ptr, len)) === len ? 1 : 0;
        },
        boot_read(offset, ptr, len) {
          return readBoot?.(offset, bytes(ptr, len)) === len ? 1 : 0;
        },
        entry() {
          onEntry?.();
        },
        disk_read(offset, ptr, len) {
          return readDisk?.(offset, bytes(ptr, len)) === len ? 1 : 0;
        },
        kernel_log(ptr, len) {
          kernelLog?.(bytes(ptr, len).slice());
        },
        write(fd, ptr, len) {
          if (!write) return;
          const chunk = bytes(ptr, len).slice();
          if (checkpointStorage) pendingOutput.push([fd, chunk]);
          else write(fd, chunk);
        },
        clock() {
          return BigInt(Math.floor(performance.now() * 1000));
        },
        random(ptr, len) {
          crypto.getRandomValues(bytes(ptr, len));
        },
        finish(kind, code, pc, ptr, len) {
          if (kind === 82 && system) {
            status = reboot;
            throw stop;
          }
          if (kind === 83) {
            const detail = len ? `${decoder.decode(bytes(ptr, len))} at PC 0x${pc.toString(16)}` : "";
            throw new GuestSignal(code, detail);
          }
          if (kind !== 69) throw new GuestBootError(code);
          status = code & 255;
          throw stop;
        },
      },
    })
  ).exports;
  const size = (elf?.byteLength ?? 0) + argv.byteLength;
  const devices =
    (readDisk ? 1 : 0) |
    (writeDisk ? 2 : 0) |
    (readByte ? 4 : 0) |
    (network ? 8 : 0) |
    (jit ? 16 : 0) |
    (readStdin ? 32 : 0) |
    (kernelLog ? 64 : 0);
  try {
    let remaining = instructionLimit;
    const start = () => {
      if (size) {
        if (size > 0x7fffffff) throw new Error("input exceeds wasm32 allocation size");
        const ptr = guest.stage(size);
        if (!ptr) throw new Error("cannot stage guest input");
        if (elf) bytes(ptr, elf.length).set(elf);
        bytes(ptr + (elf?.length ?? 0), argv.length).set(argv);
      }
      if (
        !guest.start(elf?.length ?? 0, devices, BigInt(Math.floor(Date.now() / 1000)), memoryMiB, cpuCount)
      ) {
        throw new Error("cannot initialize guest memory or executable");
      }
      if (guardBoot) {
        const retired = guest.run_slice(1, 0, false);
        if (retired < 0) throw new Error("CPU stopped before entry");
        remaining -= retired;
        retiredTotal += retired;
      }
    };
    if (guardBoot) guardBoot(start);
    else start();
    sample(performance.now());
    let nextTick = performance.now() + 10;
    let yieldAt = performance.now() + 8;
    let nextSave = performance.now() + 1000;
    while (remaining > 0) {
      if (signal?.aborted) {
        if (!guest.stop()) throw new Error("failed to flush guest storage");
        signal.throwIfAborted();
      }
      const count = Math.min(remaining, 100_000);
      const now = performance.now();
      const ticks = now < nextTick ? 0 : Math.min(0xffffffff, 1 + Math.floor((now - nextTick) / 10));
      nextTick += ticks * 10;
      const retired = guest.run_slice(count, ticks, network?.pending?.() ?? false);
      if (retired < 0) throw new Error("CPU stopped without a guest result");
      remaining -= retired;
      if (onStats) {
        retiredTotal += retired;
        if (now - sampledAt >= 1000) sample(now);
      }
      if (retired < count || (remaining && performance.now() >= yieldAt)) {
        if (checkpointStorage && (pendingOutput.length || now >= nextSave)) {
          if (!guest.sync_storage()) {
            pendingOutput.length = 0;
            throw new Error("Failed to save guest storage");
          }
          publishOutput();
          nextSave = performance.now() + 1000;
        }
        const delay = retired < count ? Math.max(0, nextTick - performance.now()) : 0;
        if (delay > 0 && network?.waitForFrame) await network.waitForFrame(delay);
        else await new Promise((resolve) => setTimeout(resolve, delay));
        yieldAt = performance.now() + 8;
      }
    }
    throw new Error("guest instruction limit exceeded");
  } catch (error) {
    if (error !== stop) throw error;
    return status;
  } finally {
    publishOutput();
    if (stats) Object.assign(stats, counters());
    sample(performance.now());
  }
}
