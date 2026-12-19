import assert from "node:assert/strict";
import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import test from "node:test";
import { assets, publish } from "../../tools/wasm/publish.mjs";
import { releaseDisk } from "../../tools/wasm/release-disk.mjs";

test("published disks preload sparse data and keep previous installations readable", async (t) => {
  const build = await mkdtemp(join(tmpdir(), "spore-release-"));
  t.after(() => rm(build, { recursive: true, force: true }));
  const out = join(build, "site");
  for (const asset of assets) {
    const path = join(build, "wasm-web", asset);
    await mkdir(dirname(path), { recursive: true });
    await writeFile(path, asset);
  }
  const chunk = 256 * 1024;
  const image = Buffer.alloc(19 * chunk + 17);
  for (let i = 0; i < 18; i++) image.fill(i, i * chunk, (i + 1) * chunk);
  image.fill(1, 18 * chunk);
  await writeFile(join(build, "root.ext2"), image);
  await publish(build, out);
  const release = JSON.parse(await readFile(join(out, "release.json")));
  // Simulate an installation published before compressed bundles were available.
  await rm(join(out, "disks", release.disk + ".packs.json"));
  await writeFile(join(build, "root.ext2"), Buffer.alloc(image.length, 42));
  await publish(build, out);

  const requests = [];
  let corrupt = false;
  t.mock.method(globalThis, "fetch", async (url) => {
    requests.push(url.pathname);
    const bytes = await readFile(join(out, url.pathname));
    if (corrupt && url.pathname.startsWith("/objects/")) bytes[0] ^= 1;
    return new Response(bytes);
  });
  const progress = [];
  const open = () => releaseDisk("https://spore.test/", release, false, {
    progress: (loaded, total) => progress.push(loaded / total),
  });
  const disk = await open();
  assert.equal(progress[0], 0);
  assert.equal(progress.at(-1), 1);
  assert.ok(progress.some((value) => value > 0 && value < 1));
  assert.equal(requests.filter((path) => path.startsWith("/objects/")).length, 2);
  requests.length = 0;
  const copy = Buffer.alloc(image.length, 0xff);
  assert.equal(disk.readDisk(0n, copy), image.length);
  assert.deepEqual(copy, image);
  assert.deepEqual(requests, []);
  corrupt = true;
  await assert.rejects(open(), /Invalid disk download/);
});
