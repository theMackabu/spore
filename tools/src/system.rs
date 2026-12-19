use crate::{Workspace, runner::qemu};
use std::{
    env,
    ffi::{OsStr, OsString},
    fs, io,
    os::unix::process::ExitStatusExt,
    path::{Component, Path, PathBuf},
    process::Command,
};

fn status(command: &mut Command) -> io::Result<i32> {
    let result = command.status().map_err(|e| {
        io::Error::new(
            e.kind(),
            format!("{}: {e}", command.get_program().to_string_lossy()),
        )
    })?;
    Ok(result
        .code()
        .unwrap_or_else(|| 128 + result.signal().unwrap_or(0)))
}

fn cargo(action: &str, build: &Path) -> Command {
    let mut cmd = Command::new("cargo");
    cmd.current_dir(env!("CARGO_MANIFEST_DIR"))
        .args([action, "--locked", "--target-dir"])
        .arg(build.parent().unwrap());
    if build.ends_with("release") {
        cmd.arg("--release");
    }
    cmd
}

pub fn build_project(build: &Path, full: bool, tests: bool) -> io::Result<i32> {
    if tests && !full {
        userland()?;
    }
    if full || tests {
        let mut cmd = cargo("run", build);
        cmd.args(["--features", "userland", "--", "_image"]);
        if tests {
            cmd.arg("tests");
        }
        return status(&mut cmd);
    }
    let mut cmd = cargo("build", build);
    if cfg!(feature = "userland") {
        cmd.args(["--features", "userland"]);
    }
    status(&mut cmd)
}

pub fn build_wasm(build: &Path) -> io::Result<i32> {
    let code = status(cargo("build", build).args([
        "-p",
        "spore-wasm",
        "-p",
        "spore-browser-upgrade",
        "--target",
        "wasm32-unknown-unknown",
    ]))?;
    if code != 0 {
        return Ok(code);
    }
    let web = build.join("wasm-web");
    fs::create_dir_all(&web)?;
    let stage = Workspace::at(&web)?;
    let sources = Path::new(env!("CARGO_MANIFEST_DIR")).join("tools/wasm");
    let cache = build.parent().unwrap().join("wasm-packages");
    for (name, url, digest, members) in [
        (
            "network",
            "https://registry.npmjs.org/unkernel/-/unkernel-0.3.0-261211-8c60aa6.tgz",
            "8171889657a74a951d824f1bc9ab8b0347b3f124aa313a3cf4f6acd64ec75a74",
            &["package/dist/_chunks/core.mjs", "package/LICENSE-MIT"][..],
        ),
        (
            "xterm",
            "https://registry.npmjs.org/@xterm/xterm/-/xterm-6.0.0.tgz",
            "908e66e04af6c8dc6b00dd3b54de088e2e81e5ed866284fd6c2fb3c2d1c7a3f6",
            &[
                "package/lib/xterm.mjs",
                "package/css/xterm.css",
                "package/LICENSE",
            ][..],
        ),
        (
            "fit",
            "https://registry.npmjs.org/@xterm/addon-fit/-/addon-fit-0.11.0.tgz",
            "26003b4517a132b64e4ff228fd88a5fda3fff5e606c76093f6dcff772e9ecec0",
            &["package/lib/addon-fit.mjs", "package/LICENSE"][..],
        ),
    ] {
        let archive = spore_packages::Archive {
            url: url.into(),
            sha256: digest.into(),
        };
        let paths = members.iter().map(PathBuf::from).collect::<Vec<_>>();
        archive.extract(&cache, &web.join(name), &paths)?;
    }
    let files = [
        "index.html",
        "terminal.mjs",
        "release-disk.mjs",
        "publish.mjs",
        "browser-disk.mjs",
        "run.mjs",
        "disk.mjs",
        "persistent.mjs",
        "input.mjs",
        "worker.mjs",
        "gateway.mjs",
        "hosts.mjs",
        "cli.mjs",
        "net.mjs",
        "serve.mjs",
        "spore_wasm.wasm",
    ];
    for file in &files[..files.len() - 1] {
        fs::copy(sources.join(file), stage.0.join(file))?;
    }
    fs::copy(wasm_module(build), stage.0.join("spore_wasm.wasm"))?;
    fs::copy(
        wasm_module(build).with_file_name("spore_browser_upgrade.wasm"),
        stage.0.join("upgrade.wasm"),
    )?;
    fs::rename(stage.0.join("upgrade.wasm"), web.join("upgrade.wasm"))?;
    for file in files {
        fs::rename(stage.0.join(file), web.join(file))?;
    }
    Ok(0)
}

pub fn publish_wasm(build: &Path, out: &Path, userland: bool) -> io::Result<i32> {
    let rc = build_wasm(build)?;
    if rc != 0 {
        return Ok(rc);
    }
    if userland || !build.join("root.ext2").is_file() {
        let rc = build_project(build, true, false)?;
        if rc != 0 {
            return Ok(rc);
        }
    }
    status(
        Command::new("node")
            .arg(build.join("wasm-web/publish.mjs"))
            .arg(build)
            .arg(out),
    )
}

pub fn serve_wasm(build: &Path, port: u16, network: bool) -> io::Result<i32> {
    let web = build.join("wasm-web");
    let server = web.join("serve.mjs");
    if !web.join("publish.mjs").is_file() || !server.is_file() {
        let rc = build_wasm(build)?;
        if rc != 0 {
            return Ok(rc);
        }
    }
    if !build.join("root.ext2").is_file() {
        let rc = build_project(build, true, false)?;
        if rc != 0 {
            return Ok(rc);
        }
    }
    let mut cmd = Command::new("node");
    cmd.arg(server).arg(port.to_string());
    if network {
        let cache = build.parent().unwrap().join("wasm-packages");
        let archive = spore_packages::Archive {
            url: "https://registry.npmjs.org/ws/-/ws-8.23.0.tgz".into(),
            sha256: "b8bd105a274ae9ca114f8c6ce4d9dbb0c764fe5118ba633c557e1703e297c587".into(),
        };
        let package = archive.fetch(&cache)?;
        let dest = cache.join("ws-8.23.0");
        if !dest.is_dir() {
            let stage = Workspace::at(&cache)?;
            let rc = status(
                Command::new("bsdtar")
                    .arg("-xf")
                    .arg(package)
                    .arg("-C")
                    .arg(&stage.0)
                    .arg("package"),
            )?;
            if rc != 0 {
                return Ok(rc);
            }
            if let Err(err) = fs::rename(stage.0.join("package"), &dest)
                && !dest.is_dir()
            {
                return Err(err);
            }
        }
        cmd.arg(crate::qemu_default(crate::arch::Arch::Aarch64))
            .arg(dest.join("wrapper.mjs"));
    }
    use std::os::unix::process::CommandExt;
    Err(cmd.exec())
}

fn wasm_module(build: &Path) -> PathBuf {
    build
        .parent()
        .unwrap()
        .join("wasm32-unknown-unknown")
        .join(build.file_name().unwrap())
        .join("spore_wasm.wasm")
}

#[derive(Default)]
pub struct WasmOptions<'a> {
    pub user: Option<&'a OsStr>,
    pub console_exec: Option<&'a OsStr>,
    pub console_args: &'a [OsString],
    pub disk: Option<&'a OsStr>,
    pub network: Option<&'a str>,
    pub memory: Option<&'a OsStr>,
    pub cpus: Option<&'a OsStr>,
    pub boot_image: Option<&'a OsStr>,
    pub persist: Option<&'a OsStr>,
    pub report: Option<&'a OsStr>,
    pub timeout: u64,
}

impl WasmOptions<'_> {
    fn command(&self, build: &Path, app: Option<&Path>) -> io::Result<Command> {
        let web = build.join("wasm-web");
        let module = web.join("spore_wasm.wasm");
        if !module.is_file() {
            return Err(io::Error::other(
                "build the Wasm kernel with spore build --wasm",
            ));
        }
        let input = app
            .map(Path::as_os_str)
            .or(self.persist)
            .or(self.disk)
            .ok_or_else(|| io::Error::other("missing Wasm boot input"))?;
        let mut cmd = Command::new("node");
        cmd.arg(web.join("cli.mjs"))
            .arg(module)
            .arg(if app.is_some() { "app" } else { "system" })
            .arg(input);
        for (key, value) in [
            ("--disk", self.disk.filter(|_| app.is_some())),
            ("--memory", self.memory),
            ("--cpus", self.cpus),
            ("--boot-image", self.boot_image),
            ("--user", self.user),
            ("--result", self.report),
        ] {
            if let Some(value) = value {
                cmd.arg(key).arg(value);
            }
        }
        if self.timeout != 0 {
            cmd.arg("--boot-timeout").arg(self.timeout.to_string());
        }
        if self.persist.is_some() {
            cmd.arg("--writable");
        }
        if let Some(settings) = self.network {
            cmd.arg("--qemu")
                .arg(crate::qemu_default(crate::arch::Arch::Aarch64))
                .arg("--net")
                .arg(settings);
        }
        if let Some(program) = self.console_exec {
            cmd.arg("--exec")
                .arg(program)
                .arg("--")
                .args(self.console_args);
        }
        Ok(cmd)
    }

    pub fn run(&self, build: &Path, app: Option<&Path>) -> io::Result<i32> {
        qemu::check_report(
            self.report,
            &[
                app.map(Path::as_os_str),
                self.disk,
                self.persist,
                self.boot_image,
                Some(build.join("wasm-web/spore_wasm.wasm").as_os_str()),
            ],
        )?;
        if let Some(persist) = self.persist {
            let base = self
                .disk
                .ok_or_else(|| io::Error::other("missing base disk"))?;
            qemu::check_report(Some(persist), &[Some(base), self.boot_image])?;
            seed_disk(Path::new(base), Path::new(persist))?;
            qemu::check_report(self.report, &[Some(persist)])?;
        }
        let writer = self
            .persist
            .or(self.disk.filter(|_| app.is_some()))
            .map(|path| {
                let file = fs::OpenOptions::new().read(true).write(true).open(path)?;
                file.try_lock()
                    .map_err(|e| io::Error::other(format!("Wasm disk busy: {e}")))?;
                Ok::<_, io::Error>(file)
            })
            .transpose()?;
        let result = status(&mut self.command(build, app)?);
        drop(writer);
        result
    }
}

pub fn userland() -> io::Result<&'static Path> {
    #[cfg(feature = "userland")]
    {
        Ok(Path::new(spore_userland::ARTIFACTS))
    }
    #[cfg(not(feature = "userland"))]
    {
        Err(io::Error::other(
            "enable full userland with spore build --userland",
        ))
    }
}

pub fn program(name: &OsStr) -> io::Result<PathBuf> {
    let path = Path::new(name);
    if path.is_file() {
        return Ok(path.into());
    }
    if matches!(path.components().next(), Some(Component::Normal(part)) if part == name) {
        let cache = env::var_os("XDG_CACHE_HOME")
            .map(PathBuf::from)
            .or_else(|| env::var_os("HOME").map(|p| PathBuf::from(p).join(".cache")))
            .ok_or_else(|| io::Error::other("package cache needs HOME or XDG_CACHE_HOME"))?
            .join("spore");
        if name == "ant" {
            return spore_packages::ant_canary(&cache);
        }
        for package in spore_packages::catalog().packages {
            if let Some(member) = package.files.iter().find(|p| p.file_name() == Some(name)) {
                let dest = cache.join("bin").join(&package.archive.sha256);
                let exe = dest.join(name);
                if !exe.is_file() {
                    let local = Path::new(env!("CARGO_MANIFEST_DIR")).join(".cache/packages");
                    let archives = if local.join(&package.archive.sha256).is_file() {
                        local
                    } else {
                        cache.join("packages")
                    };
                    package
                        .archive
                        .extract(&archives, &dest, std::slice::from_ref(member))?;
                }
                return Ok(exe);
            }
        }
    }
    Err(io::Error::other(format!(
        "executable not found: {}",
        path.display()
    )))
}

pub fn copy_disk(src: &Path, dest: &Path) -> io::Result<()> {
    let mut cp = Command::new(if cfg!(target_os = "macos") {
        "/bin/cp"
    } else {
        "cp"
    });
    if cfg!(target_os = "linux") {
        cp.args(["--reflink=auto", "--sparse=always"]);
    } else if cfg!(target_os = "macos") {
        cp.arg("-c");
    }
    if status(cp.arg(src).arg(dest))? != 0 {
        return Err(io::Error::other(format!(
            "could not copy {}",
            src.display()
        )));
    }
    Ok(())
}

fn seed_disk(base: &Path, disk: &Path) -> io::Result<()> {
    if disk.try_exists()? {
        return Ok(());
    }
    let tmp = Workspace::at(disk.parent().unwrap_or(Path::new(".")))?;
    let copy = tmp.0.join("root.ext2");
    copy_disk(base, &copy)?;
    let mut perms = fs::metadata(&copy)?.permissions();
    use std::os::unix::fs::PermissionsExt;
    perms.set_mode(perms.mode() | 0o200);
    fs::set_permissions(&copy, perms)?;
    if let Err(e) = fs::hard_link(copy, disk)
        && e.kind() != io::ErrorKind::AlreadyExists
    {
        return Err(e);
    }
    Ok(())
}

pub fn boot(
    build: &Path,
    mut vm: qemu::Config,
    image: Option<OsString>,
    reset: bool,
    console_user: Option<&OsStr>,
) -> io::Result<i32> {
    let mut _session = None;
    let image_supplied = image.is_some();
    if reset && (vm.snap || vm.root.is_some() || image.is_some()) {
        return Err(io::Error::other(
            "--reset applies to the default persistent root disk",
        ));
    }
    if let Some(image) = image {
        vm.image = image;
    } else {
        let (image, root) = if vm.mode == "integration" {
            ("test_image.img", "test_root.ext2")
        } else {
            ("image.img", "root.ext2")
        };
        let selected = vm.mode == "plain"
            && vm.root.is_none()
            && !vm.snap
            && !reset
            && build.join("system/current").try_exists()?;
        if !selected
            && (!build.join(image).is_file() || (vm.root.is_none() && !build.join(root).is_file()))
        {
            crate::image::system_image(build, vm.mode == "integration")?;
        }
        vm.image = build.join(image).into();
        let base = build.join(root);
        if vm.snap {
            vm.root.get_or_insert_with(|| base.into());
        } else if vm.root.is_none() && vm.mode == "plain" {
            _session = Some(crate::storage::session(build)?);
            let disks = crate::storage::boot(build, reset)?;
            vm.image = disks.image.into();
            vm.root = Some(disks.root.into());
            vm.root_qcow = disks.qcow;
        } else {
            let disk = vm
                .root
                .get_or_insert_with(|| build.join("run-root.ext2").into());
            seed_disk(&base, Path::new(disk))?;
        }
    }
    if vm.vars.is_none() && !vm.snap && !image_supplied {
        vm.vars = Some(build.join("edk2-vars.fd").into());
    }
    let temp;
    if let Some(user) = console_user {
        temp = Workspace::new()?;
        vm.image = crate::image::console_image(Path::new(&vm.image), &temp.0, user)?.into();
    }
    qemu::run(vm)
}

pub fn check(build: &Path, bench: bool, suite: Option<&OsStr>) -> io::Result<i32> {
    let suite = suite.unwrap_or(OsStr::new(if bench { "guest" } else { "host" }));
    let mode = match (bench, suite.to_str()) {
        (false, Some("host")) | (true, Some("inodes")) => {
            let mut cmd = cargo("test", build);
            cmd.args(["--test", "host"]);
            if cfg!(feature = "userland") {
                cmd.args(["--features", "userland"]);
            }
            if bench {
                cmd.args(["bench_inodes", "--", "--ignored", "--nocapture"]);
            }
            if build.join("root.ext2").is_file() {
                cmd.env("SPORE_TEST_ROOT", build.join("root.ext2"));
            }
            return status(&mut cmd);
        }
        (true, Some("uring")) => {
            let tmp = Workspace::new()?;
            let exe = tmp.0.join("uring-bench");
            let source =
                Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/appliance/uring-bench.c");
            let rc = status(
                Command::new("aarch64-unknown-linux-musl-gcc")
                    .args(["-O2", "-UNDEBUG", "-static"])
                    .arg(source)
                    .arg("-o")
                    .arg(&exe),
            )?;
            if rc != 0 {
                return Ok(rc);
            }
            return status(Command::new(build.join("spore")).arg("run").arg(exe));
        }
        (false, Some(suite @ ("wasm-guest" | "wasm-shell"))) => {
            let integration = suite == "wasm-guest";
            let mode = if integration { "integration" } else { "shell" };
            let code = build_wasm(build)?;
            if code != 0 {
                return Ok(code);
            }
            let code = build_project(build, true, integration)?;
            if code != 0 {
                return Ok(code);
            }
            let disk = build.join(if integration {
                "test_root.ext2"
            } else {
                "root.ext2"
            });
            let cmd = WasmOptions {
                disk: Some(disk.as_os_str()),
                network: Some("user,id=sporenet"),
                ..Default::default()
            }
            .command(build, None)?;
            crate::runner::fixtures::start(mode)?;
            let argv = std::iter::once(cmd.get_program())
                .chain(cmd.get_args())
                .map(OsStr::to_owned)
                .collect::<Vec<_>>();
            return crate::runner::harness::run(&argv, mode, false, false);
        }
        (true, Some("kwemu")) => {
            let code = build_wasm(build)?;
            if code != 0 {
                return Ok(code);
            }
            let mut cmd = Command::new("node");
            cmd.arg("--experimental-wasm-jspi")
                .arg(Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/wasm/compare.mjs"))
                .arg(wasm_module(build));
            if let Some(package) = env::var_os("UNKERNEL_PACKAGE_DIR") {
                cmd.arg(package);
            }
            return status(&mut cmd);
        }
        (false, Some("wasm-neon")) => {
            let code = build_wasm(build)?;
            if code != 0 {
                return Ok(code);
            }
            return status(
                Command::new("node")
                    .arg(Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/wasm/neon.mjs"))
                    .arg(wasm_module(build)),
            );
        }
        (_, Some("wasm")) => {
            let rc = build_wasm(build)?;
            if rc != 0 {
                return Ok(rc);
            }
            let mut cmd = Command::new("node");
            cmd.arg(Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/wasm/check.mjs"))
                .arg(build.join("spore"))
                .arg(wasm_module(build));
            if bench {
                cmd.arg("--bench");
            }
            return status(&mut cmd);
        }
        (false, Some("ports")) => {
            let mut cmd = Command::new("python3");
            cmd.arg(Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/ports/check.py"))
                .arg(build.join("spore"));
            if cfg!(feature = "userland") {
                cmd.arg("--userland");
            }
            return status(&mut cmd);
        }
        (false, Some("stress")) | (true, Some("startup")) | (_, Some("appliance")) => {
            let script = match suite.to_str() {
                Some("stress") => "stress.py",
                Some("startup") => "startup.py",
                _ => "check.py",
            };
            let mut cmd = Command::new("python3");
            cmd.arg(
                Path::new(env!("CARGO_MANIFEST_DIR"))
                    .join("tests/appliance")
                    .join(script),
            )
            .env("BUILD_DIR", build);
            if bench && suite == "appliance" {
                cmd.arg("--sweep");
            }
            return status(&mut cmd);
        }
        (true, Some("guest")) => "bench",
        (false, Some("guest")) => "integration",
        (false, Some(mode @ ("shell" | "rng"))) => mode,
        _ => {
            return Err(io::Error::other(format!(
                "unknown suite: {}",
                suite.to_string_lossy()
            )));
        }
    };
    userland()?;
    let code = build_project(build, true, mode == "integration")?;
    if code != 0 {
        return Ok(code);
    }
    let mut vm = crate::vm_config(mode);
    vm.snap = true;
    boot(build, vm, None, false, None)
}
