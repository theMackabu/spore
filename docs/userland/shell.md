# The interactive shell

Mycelium starts Bash as a login shell in the console user's home directory. Starting
another Bash keeps the current directory. The image also provides Bash as `/bin/sh`.

The default `PATH` starts with `$HOME/.local/bin` and excludes the working directory.
Run a local executable with `./name`. The image links `/var/run` to `/run` and
`/etc/mtab` to `/proc/self/mounts`.

Put interactive aliases and prompt settings in `~/.bashrc`. The default login profile
loads it for interactive Bash sessions. After editing, run `source ~/.bashrc`.

[Console unit](../../userland/etc/mycelium/console.service) · [Terminal input](../kernel/terminal.md) · [Run a confined command](../processes/confinement.md)
