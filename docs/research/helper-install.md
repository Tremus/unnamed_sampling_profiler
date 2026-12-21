# R6: installing and authorising the helper (plan 4.1, 8 item 1)

Research only. Nothing was installed, no root probe was run, no product code was written.

## 1. Answer

Recommended on macOS: ship the GUI as an `.app` bundle containing the helper and a launchd daemon plist, and register
the daemon with `SMAppService` (macOS 13+). The user approves it once in System Settings > General > Login Items
(admin authentication). After that launchd starts the helper on demand when the GUI connects to a launchd-owned socket,
and the helper exits when idle. It must be Developer ID signed (this machine has one identity, see section 3) and the
release notarised. Fallback for people who run the bare binaries (a tarball or `brew`): `profiler --install-helper`
under one `sudo`, writing the same plist to `/Library/LaunchDaemons` and the binary to `/Library/PrivilegedHelperTools`.
The manual `sudo profiler-helper` flow stays for development. There is no way around root: see 2.1.

What it costs: an app-bundle step in CMake, a daemon plist, a per-connection identity change in the helper (section 4),
a signing identity at build time, and a notarisation step for releases.

## 2. Facts

### 2.1 Why root, and why no entitlement helps
- xnu `bsd/kern/kern_ktrace.c` (apple-oss-distributions/xnu, main, read 2026-12-20): `ktrace_configure` and
  `ktrace_read_check` both end in `_current_task_can_own_ktrace()` which is `kauth_cred_issuser(...)` OR, only
  `#if DEVELOPMENT || DEBUG`, an entitlement (`KTRACE_ALLOW_ENTITLEMENT`). On release kernels the test is root only.
  `bsd/kern/kdebug.c` has no other privilege check on the kdebug sysctls. So a third party cannot get an
  entitlement that replaces root; setuid-root would be the only other route and is rejected (a setuid binary is
  reachable by every local process, and a daemon with a socket is the same exposure but auditable).
- kperf sysctls: source not read here (the fetch of `kperf` code returned nothing). Spike already works as root only.

### 2.2 Options compared
| Option | Prompts | Needs | First run | Update / remove |
|---|---|---|---|---|
| A. `sudo profiler-helper` (today) | password every launch | nothing | terminal, sudo | n/a |
| B. `SMAppService.daemon` in `.app` (recommended) | one approval in System Settings, then none | bundle, Developer ID signature, plist in `Contents/Library/LaunchDaemons/`, GUI links ServiceManagement | GUI calls `register`; status `RequiresApproval`; GUI calls `openSystemSettingsLoginItems` and shows what to click; polls `status` until `Enabled` | update: replace the app; launchd runs the helper from inside the bundle (`BundleProgram` key), so it follows the app. Remove: `unregister`, or delete the app and toggle off in Login Items. |
| C. Installer `.pkg` to `/Library/PrivilegedHelperTools` + `/Library/LaunchDaemons` | one admin password at install | signed and notarised pkg (productsign + notarytool), plist, postinstall `launchctl bootstrap` | none at first run | update: install a new pkg. Remove: uninstall script (we supply it). macOS shows a "background item added" notice. |
| D. `profiler --install-helper` under `sudo` | one `sudo` | copy, chown root:wheel, plist, `launchctl bootstrap system` | one terminal command | `--uninstall-helper`; update: rerun. Best for CLI/brew users. |
| E. `SMJobBless` | one admin prompt | `SMPrivilegedExecutables` and `SMAuthorizedClients` in plists, embedded launchd plist section in the helper Mach-O, signed | prompt | Deprecated (SDK header `ServiceManagement.h` line ~253: deprecated for SMAppService). Do not build new. |
| F. `AuthorizationExecuteWithPrivileges`, `osascript ... with administrator privileges` | every launch | none | password each time | Violates "authorised once"; the first is deprecated. |

C and D are the same files as B placed by hand. Their cost is that the daemon binary is a copy outside the app, so the
GUI must check the versions match (see 2.5).

### 2.3 What B needs, from the SDK (`ServiceManagement/SMAppService.h`)
- `+daemonServiceWithPlistName:` takes the plist name in the calling app's `Contents/Library/LaunchDaemons`; the plist may
  use the `BundleProgram` key (app-relative path of the executable) so a moved bundle still works. The header recommends the
  app live in `/Applications` (a daemon bootstraps at boot, before login).
- `registerAndReturnError:` fails with `kSMErrorLaunchDeniedByUser` until an admin approves, with `kSMErrorInvalidSignature` if the
  bundle is not signed properly, `kSMErrorAlreadyRegistered` if repeated. `status` is one of NotRegistered, Enabled,
  RequiresApproval, NotFound. `unregisterAndReturnError:` kills the running job. After an app update the header says to
  re-register (call unregister, then register) or it may not launch.
- C99 constraint: the API is Objective-C. The ui entry is C; use one small `.m` file in `src/ui/` (platform glue) or call the
  `launchctl` route (D). This conflicts with "C only" in the plan: the `.m` file is the only non-C file and is not capture code.
  The person should decide at G2 whether that is acceptable; otherwise choose C or D.
- Notarisation is not needed for a locally built, locally signed app to register (not verified), but is needed for any
  copy that goes through a download (Gatekeeper). Hardened runtime (`codesign -o runtime`) is expected for notarisation; the
  helper needs no entitlements (it holds no private entitlement, root does the work).

### 2.4 On-demand start and the socket
Today the helper creates its own socket in `/var/run/profiler` for one uid (`ipc_listen(path, uid)`, `main.c` takes
`--uid` or `SUDO_UID`) and serves a single GUI connection. Under launchd there is no `SUDO_UID`, so identity must come
from the connection. launchd's `Sockets` dictionary (`launchd.plist(5)`, SDK man page: `SockPathName`, `SockPathOwner`,
`SockPathGroup`, `SockPathMode` in decimal) creates the socket and starts the daemon on first connect; the daemon fetches the
fd with `launch_activate_socket` (`<launch.h>`). Choose mode 0660 with group `admin` (gid 80) so only admins can connect, or 0666
and let the helper test the peer. Either way the helper must accept per connection: peer uid via `LOCAL_PEERCRED`
(already `ipc_peer_uid`), reject uid 0, and use that uid as the identity for `launch`, `belongs` and `decode_set_uid`.
Exit when idle so no process stays resident (set `ExitTimeOut`, no `KeepAlive`).

### 2.5 How the GUI finds and verifies the helper, and the reverse
- GUI to helper: connect to the fixed socket path; then check that the peer is root-owned and genuine. Use `LOCAL_PEERTOKEN`
  (`sys/un.h`, audit token, not just pid, so pid reuse cannot fool it) then `SecCodeCopyGuestWithAttributes`
  (`kSecGuestAttributeAudit`) and `SecCodeCheckValidity` with a requirement string such as
  `anchor apple generic and identifier "com.example.profiler-helper" and certificate leaf[subject.OU] = "TEAMID"`.
  The OU of this machine's identity is 4548HKQWM9. A fake socket from an unprivileged user would be owned by that user,
  so also require peer euid 0 (`LOCAL_PEERCRED` `cr_uid`).
- Helper to GUI: after `ipc_peer_uid`, optionally require the peer's code signature the same way (same team). Without it any
  process of that uid could ask the helper to trace the user's own processes, which it could do anyway by other means; the
  value is defence in depth against a malicious but unprivileged program, so do it only if cheap. The T1b rule
  (uid must equal invoking user, never 0, own-uid targets only, set-id excluded) is the real boundary and stays.
- Version: `HELLO` should carry a protocol version (check `protocol.h`); the GUI offers re-register if the helper is older
  than the bundle. Path of the helper binary is never taken from the GUI.
- Windows and Linux are not applicable to these checks, see section 5.

### 2.6 Launched targets under launchd (T1g note)
T1g noted the target inherits umask, limits, process group, controlling terminal and fds 0-2 from the helper, "to revisit
if the helper runs under launchd". Under launchd fds 0-2 are `/dev/null`, there is no tty, and the environment is launchd's.
The helper therefore must take cwd, argv, envp and (ideally) stdio from the GUI request, with a policy for what is
allowed (the user's own environment is fine; the program runs as the user). This is the biggest behavioural change in
T5d and needs its own test. Not verified.

## 3. Verified on this machine
- macOS 27.0.1 (26A434), SDK 27.0, SIP enabled. One valid identity: `Developer ID Application: Tre Dudman (4548HKQWM9)`
  (`security find-identity -v -p codesigning`). The current `build/profiler-helper` is ad-hoc linker-signed.
- SDK headers read: `SMAppService.h` (API macos 13.0; declarations above), `ServiceManagement.h` (SMJobBless deprecated),
  `xpc/connection.h` (`xpc_connection_set_peer_code_signing_requirement` exists, an alternative if the transport becomes
  XPC; the plan uses a Unix socket, so not recommended), `sys/un.h` (`LOCAL_PEERPID` 0x002, `LOCAL_PEERTOKEN` 0x006),
  `Security/SecCode.h` (`kSecGuestAttributeAudit`), `launchd.plist.5` (Sockets keys).
- Existing practice: `/Library/PrivilegedHelperTools` holds third-party helpers (Docker, Native Instruments, Zoom);
  `com.docker.socket.plist` shows the by-hand `Program` plus `ProgramArguments` daemon style (option C/D).
- Not verified: that `SMAppService` registers an ad-hoc or Developer ID signed non-notarised local bundle; the exact System
  Settings wording on 27; whether launchd's `launch_activate_socket` works with a socket under `/var/run/profiler`;
  kperf's own privilege check; behaviour of the kdebug session when the helper starts from launchd rather than `sudo`
  (launchd daemons run as background-priority? `ktrace` ownership is by pid and uniqueid, so should match).

## 4. Recommended approach and size
1. Build: CMake target `Profiler.app` (`Contents/MacOS/profiler`, `Contents/MacOS/profiler-helper` or `Contents/Library/HelperTools/`,
   `Contents/Library/LaunchDaemons/<label>.plist` with `BundleProgram`, `Sockets`, `ExitTimeOut`), then `codesign --options runtime`
   with the identity from an env var (default ad-hoc for development builds). About 80 lines of CMake plus the plist.
2. Helper (`src/helper/`, `src/ipc/`): accept the socket from launchd (`launch_activate_socket`) when `--launchd` is given, else bind
   as today; identity per connection from the peer uid; exit on idle; protocol version check. About 150 lines and tests
   (a socketpair test already exists in `test_helper_unit.c`).
3. GUI (`src/ui/` glue, macOS only): `helper_install_status/register/unregister` through `SMAppService` (one `.m`, about 60 lines) or
   `launchctl bootstrap` (D, about 100 lines of C), the verify step of 2.5 (about 60 lines), and a first-run panel: state,
   "Open System Settings" button, retry. Keep it behind a platform-neutral interface (`helper_install.h`) so Windows and Linux
   plug in.
4. Release: notarise (`xcrun notarytool submit`, staple). Uninstall is `unregister` from a menu item and a note in the docs.
Total: about 400 lines plus build work; one PERSON RUN to approve in System Settings and one Developer ID signing step.
Steps for the person: choose B, C or D at G2 (and whether an `.m` file is allowed), supply the signing identity and team id
for release builds, run notarisation (needs their Apple ID app password), and approve the daemon once when T5d is tested.

## 5. Windows and Linux (one paragraph each)
- Windows: ETW kernel sessions need Administrator (or membership in Performance Log Users for user sessions; the kernel
  provider with stack sampling needs elevation, `SeSystemProfilePrivilege`). Equivalent of the helper: a Windows service
  installed once by an MSI/installer (UAC prompt at install), `sc create` or WiX, started on demand, with a named pipe
  whose DACL admits only the installing user; the GUI checks the service's binary Authenticode signature
  (`WinVerifyTrust`) and the pipe server's SID with `GetNamedPipeServerProcessId`. Not verified here.
- Linux: `perf_event_open` for sampling needs `CAP_PERFMON` (kernel 5.8+) or `perf_event_paranoid` <= 1 (for others' threads, or
  <= 2 for own user-space), not full root. Equivalent: a one-time `setcap cap_perfmon,cap_sys_ptrace+ep` on the helper (needs
  sudo once, no daemon), or a systemd socket-activated unit; the GUI verifies by `SO_PEERCRED` and the helper file's owner/mode.
  Package it as .deb/.rpm with the capability set in a postinst script. Not verified here (no Linux machine).
