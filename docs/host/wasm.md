# Run Spore in WebAssembly

Spore compiles its kernel to WebAssembly. A Rust interpreter and JIT execute the guest’s ARM64 instructions. Boot, exec, page faults, filesystems, scheduling and syscalls use Spore’s kernel implementations.

## Run an app

From the development shell, run

```sh
cargo build --release
./target/release/spore build --wasm
./target/release/spore run --wasm ant -- -e 'console.log(6 * 7)'
```

Pass a package name, an AArch64 Linux ELF or a static AArch64 FreeBSD ELF. The CLI packages a dynamic Linux executable with its interpreter and libraries. The app profile permits threads and restricts the guest to one process. Piped CLI input arrives through a guest pipe.

To save an app and run it later, use

```sh
./target/release/spore build --wasm ./my-app -o my-app.spore --lib-dir ./libs -- --version
./target/release/spore boot --wasm my-app.spore --result result.json
```

The result records the workload exit, signal or failure and the time to its first instruction fetch. Pass `--data ./data.ext2` to mount a writable ext2 or ext2+ volume at `/data`.

## Boot the full system

```sh
./target/release/spore build --userland
./target/release/spore boot --wasm
```

The default root is a disposable snapshot of `target/release/root.ext2`. Select another base with `--root`. Pass `--persist ./my-root.ext2` to seed and reuse a writable copy. Supply an ESP before `--root` to expose its bytes through `/dev/blk/boot`. Ctrl+] disconnects the host console.

CLI guests default to one CPU and 64 MiB of RAM. Use `--memory 512M` or `--smp 4` to change the configuration. Virtual CPUs have independent registers and scheduler slots and take turns executing on one host worker.

Use `--exec` to start a program on the console after the full system boots. Pass arguments after `--`. The console service runs the program directly as the selected guest user and starts the login shell when the program exits.

```sh
./target/release/spore boot --wasm --exec ant
./target/release/spore boot --wasm --exec ant -- -e 'console.log(6 * 7)'
```

## Networking

Full-system boots enable outbound IPv4 by default. Use `spore boot --wasm --offline` to disable it. For standalone apps, enable networking with `--net` or a port forward.

```sh
./target/release/spore run --wasm ant -p 8080 --env REVISION=wasm \
  --file tests/appliance/server.js=/app/server.js -- /app/server.js
```

In another terminal, `curl http://127.0.0.1:8080/` returns `wasm`. Request `/quit` to stop the server. The host uses QEMU with `-machine none` to provide Ethernet and user-mode networking. Offline boots execute the Wasm module directly.

## Browser

```sh
./target/release/spore serve --wasm
```

Open `http://127.0.0.1:3000/` or the URL printed when using `--port`. The guest boots from `target/release/root.ext2` with 1 GiB of RAM. Use `?memory=512` to boot with 512 MiB. The server builds missing boot artifacts on first use. The loading bar tracks compressed disk bytes as the browser fetches them. Spore skips empty space, downloads each bundle once per boot from the network or browser cache, and verifies the contents before starting the guest. Reads during execution use memory and local browser storage. An upgrade can require bundles from both the previous and new disks.

Open `/?exec=ant` to boot straight into the Ant REPL. Repeat `arg` to pass individual arguments, for example `/?exec=ant&arg=--version-raw`. These links use a disposable snapshot so a shared URL cannot run a program against your saved installation. Omit `exec` to return to your saved disk.

Reloading reboots the guest with your saved disk changes. Use the same browser profile and site address (including the port and deployment path) to reopen the installation. One tab can write to a saved disk at a time. A waiting tab boots automatically when the other tab closes. Files in your home directory persist. The guest recreates `/tmp` at boot. Open `/?snapshot` for a disposable session starting from the base image. Drop a local ELF, packaged app or root disk onto the terminal to start it.

The DevTools console shows guest configuration, kernel messages and CPU exceptions with the guest program counter. Run `console.table(spore.stats())` in the page console for free guest memory in KiB and CPU counters refreshed about once a second. The instruction count and rate cover completed execution slices across all guest CPUs. `compiledBlocks` counts successful trace compilations, `compiledInstructions` counts the guest instructions those traces executed, and `compileFailures` counts invalid Wasm modules. Use `jitEvictions` and `jitLookups` to diagnose cache pressure. Compare `jitRevalidations` and `jitCheckedBytes` with `codePageInvalidations`, `mappingChanges` and `syscalls` to measure how often the CPU needs to check cached code. The same counters are available through the runner’s `stats` option.

To erase the current browser disk’s changes, run `spore.resetDisk()` in that tab’s DevTools console or add `?reset` to its URL, then confirm. The guest boots from the latest published base. The reset is used once.

Browser networking is on by default on the local server and both Cloudflare domains. Add `?net=0` or `?offline` to disable it. The local server uses QEMU’s Ethernet relay unless started with `--offline`. A plain static host without a relay boots offline.

The public demo uses the MIT-licensed [Unkernel network stack](https://github.com/pithings/unkernel/tree/main/js/core) for virtual DHCP, DNS and TCP. It maps the [enabled sites](../../tools/wasm/hosts.mjs) to virtual addresses. The [Cloudflare Worker](../../cloudflare/worker.mjs) forwards HTTP GET and HEAD requests over HTTPS and carries guest TLS on port 443 over a same-origin Wisp WebSocket. Cloudflare restricts direct TCP to some destinations, including its own network. Try `curl http://example.com/` or `curl https://api.github.com/`. Other ports, external UDP and inbound connections are unavailable on the public demo.

Use `?app=./my-app.spore` to launch a hosted app instead. The JavaScript API accepts custom block and Ethernet devices, a cancellation signal and an instruction budget. [Launcher](../../tools/wasm/run.mjs)

## Publish a browser update

To rebuild the kernel, userland and data files listed in `userland/image.manifest`, publish to the running local server:

```sh
./target/release/spore publish --wasm --userland
```

For a kernel or browser runner update, omit `--userland` to reuse the built disk. To publish a public site, supply its output directory:

```sh
./target/release/spore publish --wasm --userland ./dist/spore
```

Serve the directory over HTTPS. Upload `objects/`, `disks/`, `releases/` and `index.html` first, then replace `release.json` last. Keep prior objects, disk descriptors and releases across deploys, including when deploying from clean CI checkouts. Returning installations can still reference their original backing disk. Cache the versioned files as immutable and have the CDN revalidate `release.json` and `index.html`. Static hosting needs only ordinary HTTP GETs.

Open tabs check the server every five seconds and when brought to the foreground. A new release checkpoints the disk and restarts the guest. Running processes restart. Returning browsers check on their next visit. A kernel-only update reuses the saved disk. For a changed base, the browser merges the previous defaults, incoming files and a copy of the saved installation locally. Stock files update, local files and installed packages survive, and conflicting incoming files receive a `.spore-new` suffix. The new disk is selected after the merge succeeds. Allow enough browser storage for a temporary copy of the saved changes.

For the first rollout from the older runner, publish the same base at the same URL first so existing browser saves can be adopted. Tabs running the older code need one reload to pick up the update checker.

### Deploy to Cloudflare

From the repository root, preview the build and then deploy to both `spore.mack.pet` and `spore.themackabu.dev` with Wrangler.

```sh
direnv exec . npx wrangler deploy --dry-run
direnv exec . npx wrangler deploy
```

Every Wrangler build refreshes the Ant canary, rebuilds the userland image and publishes the browser release in `dist/spore/`. Preserve `dist/spore/` between deployments so returning browsers can read older disks. Each hostname has its own browser saves.

## Verification

| Command | Coverage |
|---|---|
| `spore test wasm` | QEMU differential tests, musl and FreeBSD executables, memory protections, self-modifying code, signals, TLS, SMP, crypto, app policy and persistent boot |
| `spore test wasm-guest` | The full guest integration disk, UDP echo and blocked console reads |
| `spore test wasm-shell` | Installed commands, shell, TLS, compiler and shutdown |
| `spore test wasm-neon` | 285 upstream SIMDe test executables compiled for ARMv8-A |
| `spore bench wasm` | Spore’s interpreter and JIT on the same ARM64 integer loop |
| `spore bench kwemu` | Matched Spore and unkernel runs using the same guest disk and binaries |

Ant and Bun 1.4.5 executed JavaScript. Claude Code 2.1.332 printed its version and help, and displayed its welcome screen with 512 MiB of guest RAM. The interactive check ended at the offline connectivity screen.

The hosted CPU advertises the same FP, Advanced SIMD, CRC32, AES, PMULL, SHA1, SHA2 and LSE atomic capabilities as native AArch64 Spore. JIT traces track their physical code pages across virtual CPUs. After writes or mapping changes, the JIT checks the affected spans before reuse. Compiled loads and stores use permission-checked guest translations. [SIMDe suite revision](https://github.com/simd-everywhere/simde/tree/fdf984310d6d6b2fa5426fcf66bc227e04609c3f) · [kwemu measurements](wasm-benchmarks.md)
