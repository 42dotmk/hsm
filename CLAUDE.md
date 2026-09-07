# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

hsm is a runit-style service supervisor for Linux in ~700 lines of C11. Two binaries from two files: `hsmd.c` (daemon: one poll loop supervises every service — no process-per-service like runit) and `hsm.c` (client: joins its args into one text line, sends it over a unix socket, prints the reply; `check NAME` retries for `checkwait` seconds). `log.c` holds log rotation. Compile-time config in `config.h` (paths for the user and the system mode, `throttle`, `killwait`, `checkwait`, the pid 1 boot/shutdown script paths, log rotation knobs, `MAXSV`/`NAMEMAX`), suckless style.

Three modes, chosen at startup with no flags: a user's hsmd supervises `~/.config/hsm/sv`; root's supervises `/var/service` (runit's layout) with the socket in `/run` and logs under `/var/log/hsm`, so it can be runit's stage 2; pid 1 additionally runs `/etc/hsm/boot` before and `/etc/hsm/shutdown` after, and ends with reboot(2). hos boots with `init=/usr/bin/hsmd`; the boot/shutdown scripts are hos overlay files, not part of this repo. Void's own `sv`, `halt`, `reboot`, `poweroff` and `shutdown` (runit, runit-void) work unchanged because hsmd speaks runit's on-disk protocols: a `supervise/` directory per service (20-byte `status`, the `ok` fifo sv probes, the `control` fifo it writes commands to) and, as pid 1, runit-init's shutdown request (`/etc/runit/stopit` made executable, then SIGCONT; `/etc/runit/reboot` executable means reboot rather than poweroff).

## Build and test

    make            # builds ./hsmd and ./hsm
    make install    # symlinks into ~/.local/bin
    make clean

No test suite or linter; `-std=c11 -pedantic -Wall -Wextra` must stay clean. Test by hand: create a throwaway service dir (a subdirectory of `svdir`, default `~/.config/hsm/sv`, containing an executable `run` script that execs a foreground process), run `./hsmd` in a terminal (it runs in the foreground and logs to stderr), drive it with `./hsm` (`status` / `up NAME` / `down NAME` / `restart NAME` / `check NAME` / `rescan`). A second hsmd refuses to start if the socket is connectable. Unix socket paths are limited to 108 bytes, so a test `$HOME` must be short (`/run/user/$UID/...`, not a deep tmp path). Runit's real client works against the same setup: `SVDIR=$HOME/.config/hsm/sv sv status|check|down|up|restart|pause|cont NAME` (`sv -v restart` and `sv stop/start` wait through the status file); after hsmd exits, `sv status` must say "runsv not running". A dangling `supervise` symlink in a service dir (Void's `/etc/sv/*/supervise -> /run/runit/supervise.NAME`) must get its target created.

The pid 1 path is testable without a machine: as the init of a user+pid namespace (`unshare -Urm`, tmpfs over `/run` and `/var/log`, `mkdir -p /run/runit/runsvdir/current` so `/var/service` resolves, then `exec unshare -pf --mount-proc hsmd`) reboot(2) ends the namespace — the outer `unshare` exits 129 for reboot, 130 for poweroff/halt. A service whose `run` execs `runit-init 6` (or `0`) in there exercises the stopit protocol end to end. The end-to-end check is hos's `vmtest.py`, which boots the real ISO under qemu with a static hsmd injected through the initrd and drives the serial console (scenarios `pid1`, `reboot`, `runit`).

## Architecture

Everything sequential in `main()`'s poll loop over four fd groups: the signalfd, the listening control socket, one log pipe per service, and one `supervise/control` fifo per service. There are no threads and no async signal handlers — signals (SIGCHLD → `reap()`, SIGHUP → `scan()`, SIGTERM/SIGINT → shutdown) arrive as data through the signalfd.

Per-service state machine: `state` (SDOWN/SUP/STERM/SFINISH) vs `want` (WANTUP/WANTDOWN), reconciled by `tick()` each loop iteration. `tick()` is also the only timer: it computes the poll timeout from each service's `deadline` (throttled restart when SDOWN, SIGKILL escalation when STERM or a stuck SFINISH). The key functions map cleanly: `spawn()`/`start()` (fork/exec `./run` in a fresh session with cwd = the service dir), `stop()` (SIGTERM to the process *group*, `kill(-pid)`), `reap()` (waitpid loop, restart-throttle deadline via `settle()`, and `./finish` with runit's exit-code/signal arguments — while it runs `pid` is the finish pid), `handleclient()` (the whole wire protocol — plain text lines, one line in / reply out / close), `scan()` (directory rescan; a vanished dir means stop-then-forget), `shutdownall()` (every service wants down; the loop exits once all are dead), `runscript()` (pid 1 boot/shutdown scripts, run to completion on the console). The runit side: `opensupervise()` (the directory, following a dangling symlink, and the two fifos — the `ok` read end is held open for the service's lifetime, the `control` fifo gets a write end too so it never reads EOF), `writestatus()` (called from `tick()` for every service every round; a no-op unless the derived status bytes changed, so no other code path has to remember it; the TAI64N stamp moves only with pid/state, like runsv's), `handlecontrol()` (one letter per command, several per read — `sv restart` writes "tcu"), `handlestopit()` (SIGCONT as pid 1: check and clear the execute bits).

Invariants to preserve:

- **The service list is runtime data** (directories under svdir, runit contract: executable `./run`, optional `down` file suppresses autostart) — never move it into `config.h`.
- **Each service runs in its own session** (`setsid`) so stopping signals the whole tree; hsmd is a child subreaper (`prctl`) so orphans of double-forking services get reaped in `reap()` (unknown pids are reaped and ignored).
- **Log pipes outlive restarts on purpose.** hsmd keeps *both* pipe ends (`outfd`/`infd`): keeping the write end means no EOF handling and grandchild output keeps landing in the same log; output flows through hsmd (not straight to a file) precisely so `log.c` can rotate while the service runs. Don't "fix" the retained write end.
- **In the main loop, service pipes and control fifos are handled before signals/clients** — `handlesignals()`/`handleclient()` can rescan and reorder `sv[]`, which would invalidate the pfd→service mapping built that round.
- Client-visible states are derived, not stored: `run`, `term`, and SDOWN splits into `wait` (want up, restart pending) vs `down` — see `statename()`.
- An explicit `up`/`restart` clears the throttle deadline; only crash-loop restarts wait it out. A control-fifo `u` clears it only while SDOWN: during STERM the deadline is the SIGKILL timer (`sv restart` sends `t` then `u`).
- **As pid 1 hsmd never exits and ignores its arguments.** dracut hands init every kernel command-line word after `init=`, so a usage error there would panic the kernel; `die()` execs a rescue shell instead of exiting. Signals still arrive through the signalfd (the kernel only discards *unhandled* signals for init; blocked ones queue), ctrl-alt-del is turned into SIGINT with `reboot(RB_DISABLE_CAD)`. PATH is set only when the launcher gave none.
- The system mode writes nothing into service dirs except runit's `supervise/` (which Void's packages symlink into `/run` for exactly that reason): they are package files and `log/` is a directory there. Logs go to `sys_logdir/NAME/`. `sv status` still warns about `log/` — there is no log sub-service — that is cosmetic.
- `/var/service` resolves through `/run/runit/runsvdir/current`, which runit's stage 2 used to create at boot; hos's boot script and stage-2 replacement create it. hsmd itself does not.

Deliberately absent (don't add without being asked): service dependencies, readiness notification, restart backoff, runlevels.

## Style

clang-format via the repo's `.clang-format` (shared across the siblings: 4-space indent, attached braces, 80 columns), `/* */` comments, lowercase names, C11, fixed-size arrays. Keep it small and readable; prefer deleting features to adding flags. The sibling projects (hed, hws, hwm, htray) share the makefile/install shape.
