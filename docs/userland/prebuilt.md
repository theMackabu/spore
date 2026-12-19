# Building the guest package set

The package manifest pins archive URLs and SHA-256 hashes and lists the files to extract.

Ant follows the [canary manifest](https://manifest.antjs.org/v1/latest?channel=canary).
Every full userland image build and named `ant` app build checks the current Linux AArch64
musl artifact. Spore checks the download's revision, size and ELF architecture and caches
the binary by revision and artifact ID. Reuse requires a matching local SHA-256 digest.
A failed manifest lookup stops the build.

The first build downloads the packages. Later builds reuse verified copies in
`.cache/packages/`, including after a clean build directory. The image manifest assigns
guest paths and shared-library links. [Package pins](../../userland/prebuilt/packages.json) · [Extractor](../../tools/packages/src/lib.rs) · [Image manifest](../../userland/image.manifest)

The `share_tree` field selects a directory under `usr/share` to extract with its
subdirectories intact. The image uses it for manual pages, time zones, locale catalogs
and ltrace function prototypes.

The strace build uses a pinned source archive and the elfutils SDK. Spore reports
its own version through uname. The guest build uses the previous thread ID from
a ptrace exec event even when the release number is below 3.0. This lets strace
follow a worker thread that becomes the process leader during exec.
[Build script](../../userland/usr/local/bin/strace/build.sh) · [Patch](../../userland/usr/local/bin/strace/exec-tid.patch)

Some dependencies are build inputs only. Curl and trustd link against mbedTLS 4.
The separate apk-tools build uses mbedTLS 3 and zlib. Alpine supplies wide-character
ncurses and the xterm-256color description. The host unpacks Void's narrow ncurses
library with zstd. [SDK assembly](../../tools/packages/src/lib.rs) · [Guest build](../../userland/build.rs)

[Installed programs](packages.md) · [Image builder](../host/build.md)
