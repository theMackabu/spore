use std::path::Path;

fn main() {
    if std::env::var("TARGET").unwrap() != "wasm32-unknown-unknown" {
        return;
    }
    let kernel = Path::new("../..");
    let mut cc = cc::Build::new();
    cc.env("SOURCE_DATE_EPOCH", spore_build::build_epoch())
        .compiler("clang")
        .archiver("llvm-ar")
        .no_default_flags(true)
        .flag("--target=wasm32-unknown-unknown")
        .std("c23")
        .flags([
            "-O2",
            "-ffreestanding",
            "-ffunction-sections",
            "-fdata-sections",
        ])
        .include(kernel)
        .include(kernel.join("include"))
        .define("SPORE_USERLAND", None)
        .define("SPORE_MACHINE", "\"aarch64\"")
        .define(
            "SPORE_VERSION",
            format!("\"{}\"", env!("CARGO_PKG_VERSION")).as_str(),
        );
    cc.files(spore_build::kernel_runtime_sources(kernel));
    for file in [
        "abi/linux/aarch64/syscall.c",
        "abi/linux/aarch64/trace.c",
        "abi/freebsd/dispatch.c",
        "abi/freebsd/aarch64/syscall.c",
        "init/process.c",
        "init/profile.c",
        "init/rootfs.c",
        "init/payload.c",
        "arch/aarch64/signal_frame.c",
        "arch/aarch64/frame.c",
        "arch/wasm/platform.c",
        "arch/wasm/input.c",
    ] {
        let path = kernel.join(file);
        println!("cargo:rerun-if-changed={}", path.display());
        cc.file(path);
    }
    for dir in ["include", "init"] {
        println!("cargo:rerun-if-changed={}", kernel.join(dir).display());
    }
    cc.compile("wasm_kernel");
    let out = spore_build::output_dir();
    let symbols = spore_build::kernel_symbols(&out.join("libwasm_kernel.a"), &out);
    cc::Build::new()
        .compiler("clang")
        .archiver("llvm-ar")
        .file(symbols)
        .compile("wasm_symbols");
    println!("cargo:rustc-link-arg=--fatal-warnings");
    println!("cargo:rustc-link-arg=--export-table");
    println!("cargo:rustc-link-arg=--growable-table");
}
