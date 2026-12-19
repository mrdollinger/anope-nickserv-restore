# ns_restore: keep people identified across an InspIRCd restart

This modujle was coded to be used with the Flying Monkey IRC server at https://www.flyingmonkey.au.

An Anope module. When InspIRCd restarts (for example after a glibc update), everyone is disconnected and
Anope forgets who was identified. Users reconnect within seconds, but if they don't re-identify quickly,
NickServ's nick protection renames them. This can be disruptive on IRC servers that only have one server.
The purpose of this script is to enable a small window on the restart of InspIRCd to allow previously
connected users to be automatically reidentified so that they are not forced to change to a Guest nick if
they happen to not be at their computer when this occurs. This is intended to offer some level of
convenience during a narrow time window to avoid inconveniencing users while keeping the risk of malicious
activity low

- Works with **Anope 2.0.x and 2.1.x** (one source file builds on both).
- Works with the **stock Ubuntu `anope` package**: you do not build your own Anope, only this one module.
- No SASL requirement. It works with ordinary `IDENTIFY`, SASL, certfp, or any other way Anope logs people in.

Version 1.0 of the module. Layout of this archive:

```
README.md
src/ns_restore.cpp                  the module (single file)
scripts/ns_restore-build.sh         Ubuntu / Debian layout: builds against the stock `anope` package, rebuilds after apt upgrades, warns when out of date
scripts/ns_restore-build-standard.sh  standard (upstream) layout: builds against an Anope you compiled yourself, on any distribution
examples/modules.conf.snippet       module configuration (all options, with defaults)
examples/nickserv.conf.snippet      enables /NS SET RESTORE (per-user opt-out)
examples/anope-systemd-dropin.conf  optional systemd drop-in: restart Anope with InspIRCd (separate from the module)
```

---

## Which build script do I need?

There are two, because the module has to be compiled against the Anope you actually run, and Anope ends up in
different places depending on how it was installed.

| You run... | Use | Anope layout | Instructions |
|---|---|---|---|
| Anope from the **`anope` package on Ubuntu** (this is the tested setup) | `scripts/ns_restore-build.sh` | `/etc/anope`, `/usr/lib/anope/modules`, `/var/lib/anope/db`, `/var/log/anope` | section 2 |
| Anope from Debian's package on a **Debian-based distribution**: Debian, Linux Mint, Pop!_OS, Raspberry Pi OS, Kali, Devuan, MX Linux and other apt/dpkg derivatives | `scripts/ns_restore-build.sh` | same as Ubuntu | section 2 (adjust the `deb-src` step to your release) |
| Anope you **compiled from the upstream source** (`./Config` or `cmake`), on any distribution, including Ubuntu and Debian | `scripts/ns_restore-build-standard.sh` | `<instdir>/bin`, `conf`, `data`, `lib/modules`, `logs` | section 3 |
| Anope on **Fedora, RHEL, Rocky, AlmaLinux, openSUSE, Arch, Alpine, Gentoo, FreeBSD** and similar | `scripts/ns_restore-build-standard.sh`. These systems do not use Debian's package layout, and the usual way to run Anope on them is a source build | the upstream layout, or wherever your build put it | section 3 |

Rule of thumb: if `/usr/lib/anope/modules` exists and `dpkg -l anope` shows the package, use
`ns_restore-build.sh`. If you chose the install directory yourself, use `ns_restore-build-standard.sh`.

If your distribution ships its own Anope package with a layout of its own, use `ns_restore-build-standard.sh` and
pass the modules directory with `--moddir`. That script only needs to know where the `.so` goes and which source
tree matches your Anope. Which distributions ship an Anope package, and where they put things, varies by release
and has not been verified per distribution here, so check your package's file list (for example `rpm -ql anope`
or `pacman -Ql anope`) for the directory holding `chanserv.so`.

Only `ns_restore-build.sh` has the apt hook, the daily check and the rebuild warning (section 2.7). They depend on
dpkg package versions, which a source build does not have.

---

## 1. How it works

1. Whenever someone is logged in to an account (by any method) the module records their **nick**, **account** and
   **IP address**. The list is kept in memory and saved to a small file (`ns_restore.db`, mode 0600).
2. When the link to the IRCd drops, or services shut down, that list is frozen as "pending". On a normal
   `systemctl restart inspircd`, InspIRCd disconnects its linked servers (Anope) *before* it quits its users, so
   at that moment everybody is still marked as identified. That is what the module captures.
3. When services link again, a window opens (default 5 minutes), provided services were not down longer than
   `maxdowntime`. Anyone who connects with the **same nick from the same IP** as a pending record is logged in to
   that account, before NickServ's nick protection looks at them, and is sent a NickServ notice saying so.
4. When the window closes, every unclaimed record is thrown away and **one summary line** is written to the
   services log, for example:

   ```
   NS_RESTORE: restore summary (window closed): 11 of 14 users restored, 3 not restored (1 did not reconnect,
   1 reconnected from a different address, 1 skipped (shared address, oper or excluded)); channel status:
   9 restored (OP 7, VOICE 2), 1 already in place, 2 not reapplied (user did not rejoin that channel in time)
   ```

   The reasons shown are only the ones that happened: *did not reconnect*, *reconnected from a different address*
   (the nick is back, but not from the recorded IP), *identified another way* (SASL, certfp or by hand before the
   module got to them), *refused* (the account was dropped, opted out or the nick was registered again),
   *skipped* (dropped when the link went down: shared address, IRC oper, excluded) and *expired* (services were
   down longer than `maxdowntime`). If the link drops again before the window closes, the line is written then,
   marked "window cut short". It goes wherever your `log` blocks send module messages; the example
   `services.conf` writes them to `services.log`.

### Catching up with people who are already logged in

On first run (or whenever the saved list is missing or stale) the module also checks everyone who is logged in at
that moment and adds them to its list with their IP address. This happens when services link, when the module is
loaded into a running Anope, and about once a minute, so you do not have to wait for people to log in again. The
log says how many it found, for example `link synced: 3 identified users were not being tracked and have been added`.
IRC opers, excluded and opted-out accounts, exempt addresses and users with no usable address are not added.

### Reconnecting when the IRCd restarts (`autoreconnect`, off by default)

Anope quits when the IRCd sends it an `ERROR` line, and the services log then says `Received ERROR from uplink: ...`
(a plain closed connection is different: Anope retries by itself every `retrywait`). With `autoreconnect = yes`:

- an `ERROR` on a fully established link is ignored, so Anope stays up and reconnects by itself. An `ERROR` during
  the handshake (wrong password, missing InspIRCd module) is not ignored, so real configuration errors still stop Anope;
- while the link is down the module checks, with a plain TCP connect to the uplink address, whether InspIRCd is
  accepting connections again, and logs it;
- if InspIRCd has been back for `reconnectgrace` (20s) and services have still not relinked, they restart themselves
  in place, the same as `/msg OperServ RESTART`. `reconnectrestart = no` turns this off. Restarts are limited to
  `reconnectmaxrestarts` (3) per `reconnectrestartperiod` (30m), counted in `ns_restore.db.restarts` next to the state
  file so the count survives the restart; past the limit services stay up and leave it to Anope's own retry;
- `reconnectgiveup` makes Anope exit if InspIRCd has not returned after that long (default: wait forever).

Set `options { retrywait = 10s }` in `services.conf` as well; the default 60s makes Anope's own retry slow. Timers only
run when Anope's main loop wakes up (`options:readtimeout`, 5s by default), so expect a delay of several seconds.

If the services process exits for another reason (for example it is run from a terminal and the first reconnect
failure is fatal, which is what Anope does when it is attached to a terminal) no module can help, because the module
is gone with the process. Use `examples/anope-systemd-dropin.conf` for that case. To see which case you have, look in
the services log after an InspIRCd restart: `Received ERROR from uplink` means the first case, `Unable to connect to
any uplink` the terminal case, and repeated `Disconnected, retrying in N seconds` means Anope is alive and just waiting.

### Op and voice

For every tracked user the module also remembers the channels where they had **op or voice** (`statusmodes`,
default `OP VOICE`; `HALFOP`, `PROTECT` and `OWNER` can be added), including status someone gave them by hand
rather than through ChanServ access. It is refreshed at every save (about once a minute) and at the moment the link
drops, and is saved in `ns_restore.db` next to the record.

When a person is restored, the module watches their joins until the window closes. Each time they enter a channel
they had status in, the same mode is set (by services) if they do not already have it. A user who is already in the
channel when services link, or whom ChanServ has already opped, is left alone and counted as "already in place".
Set `restorestatus = no` to turn this off.

Registered channels can undo a restore: ChanServ may lower the channel's timestamp to its registration time and
reset it (`always_lower_ts`, or when it joins the channel itself), and the IRCd then strips the status it had just
given the first person in. To cope with that, the module handles joins after ChanServ has, and checks again three
seconds after every grant, giving back anything that went missing in between. The log shows each step:

```
NS_RESTORE: recorded op/voice for 3 of 4 users (5 channels)          <- when the link dropped
NS_RESTORE: gave OP back to alice in #test
NS_RESTORE: gave OP back to alice in #test again: it was removed after the first restore
NS_RESTORE: bob already had OP in #test, checking again shortly
```

If op still does not come back, those lines say where it stopped: not recorded, not rejoined in time, or removed
after the second check.

People who quit normally (closing their client, a ping timeout, a connection reset) are removed from the list at
that moment, so they are **not** restored.

### Guardrails

- A record is **single use**.
- The nick must match exactly and the IP must match exactly (IPv6 on a /64 by default). A wrong-IP attempt does
  not use up the record, so the real owner can still reconnect.
- An IP that had **more than one identified account** on it when the link dropped is skipped entirely (shared NAT,
  VPN exit, gateways). With `strictsharedips = yes`, an IP that had **more than one user connected at all**
  (identified or not) is skipped too.
- **Op and voice** are only given back to a user who was just restored by the module, is still identified to that
  account, and enters a channel they held that status in before the restart, while the window is open. Only the modes
  in `statusmodes` are ever tracked or restored (op and voice by default). Nobody gets a status they did not have.
- A record is tied to the **registration time of the nick**, so a nick that was dropped and registered again by someone
  else is never matched to an old record.
- **IRC opers** (netadmins etc.) and **services opers** are not restored unless you turn on `restoreopers` /
  `restoreservicesopers`.
- Accounts can opt out: `/msg NickServ SET RESTORE OFF`.
- Accounts listed in `exclude`, addresses in `exemptips` (loopback by default), suspended and unconfirmed accounts
  are never restored.
- Nothing is restored if services were down longer than `maxdowntime`.
- Every restore is logged, and the user is told what happened. The log shows the displayed (cloaked) host, never
  the real address.
- It works through cloaking: matching uses the real IP that InspIRCd sends to Anope, not the displayed host, and
  users toggling `+x` make no difference.

### What it does not cover

- Someone who comes back after the window, or from a different IP (phones often change address), goes through
  normal nick protection. SASL or certfp (client certificate login) covers those people exactly and is worth
  promoting alongside this module.
- IP matching is not proof of identity. It is a convenience for the few minutes after a restart. Keep the
  guardrails on, add bouncer and web-gateway addresses to `exemptips`, and keep `window` short, to provide a
  balance between convenience and security. After all, the intent of this script is to minimise disruption
  during a narrow window where the risk of a user doing something hostile is low.

---

## 2. Install on Ubuntu with the stock `anope` package (Debian-layout distributions)

This section uses `scripts/ns_restore-build.sh`. It applies to Ubuntu and to the other Debian-package distributions
listed in the table above. If you built Anope yourself, go to section 3.

Tested layout: Ubuntu's `anope` 2.0.17 (Ubuntu 26.04), service `anope`, config in `/etc/anope`, modules in
`/usr/lib/anope/modules`, data in `/var/lib/anope/db`, logs in `/var/log/anope`.

### 2.1 Why a build step is needed

A loadable Anope module has to be compiled against the same Anope source as the installed package. The Ubuntu
package does not ship development headers, so `scripts/ns_restore-build.sh` fetches Ubuntu's own `anope` source
package (same version, with Ubuntu's patches applied), builds only `ns_restore.so` with the same settings the
package uses, and installs it into `/usr/lib/anope/modules/`. Your Anope itself stays the unmodified Ubuntu
package.

### 2.2 Prerequisites

```
sudo apt install build-essential cmake dpkg-dev
```

Source packages must be enabled. On Ubuntu 24.04 and later (deb822 sources):

```
sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
sudo apt update
```

(Check that the file name matches your system. Older systems use `/etc/apt/sources.list` with `deb-src` lines.)

### 2.3 Build and install the module

From the directory where you unpacked this archive:

```
sudo ./scripts/ns_restore-build.sh --install-hook --cpp src/ns_restore.cpp
sudo ns_restore-build.sh
```

- `--install-hook` copies the script to `/usr/local/sbin/`, the source to `/usr/local/share/ns_restore/`, and
  creates `/etc/apt/apt.conf.d/99ns-restore`, which rebuilds the module automatically after apt changes the
  `anope` package version. It also adds `/etc/cron.daily/ns-restore-check`, a once-a-day safety net that warns if
  the module is out of date anyway (see section 2.7).
- The second command does the first build (about a minute on a small server) and writes
  `/usr/lib/anope/modules/ns_restore.so`.
- The package does not restart Anope by itself on upgrade, so a rebuilt module is in place before your next
  restart. If the hook ever prints `rebuild FAILED`, run `sudo ns_restore-build.sh` by hand before restarting Anope.

If you edit the source later, run `sudo ns_restore-build.sh --cpp /path/to/ns_restore.cpp` again, or copy the file
to `/usr/local/share/ns_restore/ns_restore.cpp` so the hook uses it.

### 2.4 Configure

Add the module block from `examples/modules.conf.snippet` to `/etc/anope/modules.conf`. Everything in it is
optional; the values shown are the defaults. At minimum add the block with just the name:

```
module { name = "ns_restore" }
```

Add the two commands from `examples/nickserv.conf.snippet` to `/etc/anope/nickserv.conf` to enable the per-user
opt-out (`/msg NickServ SET RESTORE OFF`).

Add your bouncer and web-gateway addresses to `exemptips`. Otherwise everyone behind one of those looks like a
single shared IP.

Add your own services-admin account names to `notify` if you want to be messaged when the module needs a rebuild
(section 2.7):

```
module { name = "ns_restore"  notify = "youraccount anotheradmin" }
```

### 2.5 Load it

```
sudo systemctl restart anope
sudo grep NS_RESTORE /var/log/anope/services.log
```

Restarting Anope on its own does not disconnect anyone. You should not see errors; the module logs `NS_RESTORE:`
lines when it freezes a list, opens a window and restores people.

### 2.6 Test with a throwaway account

1. Register a test nick, stay identified, and keep that connection open.
2. `sudo systemctl restart inspircd`
3. Reconnect with the same nick from the same address. You should be identified immediately, with a NickServ
   notice, and `NS_RESTORE: automatically identified ...` appears in the log.
4. If you had op or voice in a channel (given by hand, not through ChanServ access), rejoin it: you should get the same
   status back. When the window closes, a `restore summary` line appears in the log.
5. Repeat, but this time quit your client normally *before* the restart. You should get the normal "this nickname
   is registered and protected" message instead.

A restart order that works well: `systemctl restart anope`, then `systemctl restart inspircd`. Users stay identified
through an Anope-only restart, and the module relearns them from the link, so both orders work.

### 2.7 Rebuild warnings

The module has to be rebuilt whenever Ubuntu changes the `anope` package version (any change, including a small
patch-level update). Normally the apt hook does that on its own. If it could not, you are told:

1. **A rebuild fails** (no `deb-src`, the source for the new version is not published yet, a compiler error), or
   **the daily check finds the module out of date** (for example the hook never ran because anope was installed
   with plain `dpkg -i`). The script writes a one-line reason to `/var/lib/anope/db/ns_restore.needs-rebuild`.
2. **The module picks the file up** (it looks about once a minute, at link time, and when it loads) and
   - always writes `NS_RESTORE: REBUILD NEEDED: <reason>` to the services log;
   - has **NickServ** message every online user who is identified to an account listed in `notify`, once per
     warning. Anyone listed who identifies later gets it then. All sessions of one account are told together.
3. **A good build deletes the file**, which ends the warning (`NS_RESTORE: rebuild warning cleared` in the log).

Notes:

- `notify` takes **account names**, not nicks. Whoever is identified to that account gets the message, whatever nick
  they are using, and nobody can receive it by taking over a free nick.
- A person who identifies within a minute of the warning appearing is told at the next check, up to a minute later.
- When the apt hook fails, the script also mails `root` if the machine has a `mail` command. The daily check does
  not mail by itself; cron mails whatever it prints, so you hear from it only when a rebuild is due.
- The module can only warn while it is loaded. If a new Anope refuses an out-of-date module, the log, the apt
  output and the mails are what you will see.
- `sudo ns_restore-build.sh --check` does the same check by hand: it builds nothing, prints the reason and exits
  with status 3 when a rebuild is due.
- A rebuild that succeeds does **not** message anyone. Restart Anope afterwards to load the new module.

---

## 3. Install with a source-built Anope (standard layout, any distribution)

This section uses `scripts/ns_restore-build-standard.sh`. It is for an Anope you compiled yourself, where
everything lives under one install directory (the one you gave `./Config`, or `-DINSTDIR` to `cmake`):

```
<instdir>/bin  <instdir>/conf  <instdir>/data  <instdir>/lib/modules  <instdir>/logs
```

### 3.1 Prerequisites

A C++ compiler, `make` and `cmake`. For `--version` you also need `curl` and `tar`.

- Fedora / RHEL family: `sudo dnf install gcc-c++ make cmake`
- openSUSE: `sudo zypper install gcc-c++ make cmake`
- Arch: `sudo pacman -S base-devel cmake`
- Alpine: `sudo apk add build-base cmake`
- Debian / Ubuntu with a source-built Anope: `sudo apt install build-essential cmake`

**CMake version.** Upstream Anope 2.0.x cannot be configured by CMake 4.0 or newer (it relies on features CMake 4
removed). Anope 2.1.x has no such limit: it configured and built the module with CMake 4.5. Debian and Ubuntu patch
their 2.0 source packages, which is why `ns_restore-build.sh` is unaffected.

The script reads the Anope version from the source tree and handles this for you:

- **Anope 2.1.x:** it uses whatever `cmake` you have.
- **Anope 2.0.x:** it prefers a CMake older than 4.0 that is already on the machine: the one your existing build
  tree was configured with, then `cmake`, `cmake3`, `/opt/cmake*`, or a copy it fetched earlier.
- **No suitable CMake found (2.0.x):** it tries the newest one it has anyway, in case your source tree is patched.
  If that fails, it downloads the official CMake 3.31.10 binary from GitHub (Linux x86_64 and aarch64), checks it
  against a SHA-256 value built into the script, and keeps it in `~/.cache/ns_restore/cmake`. Nothing is installed
  system-wide. Add `--no-fetch-cmake` to disable the download.
- **Alpine (musl), FreeBSD, or other CPUs:** the download does not apply. Install a CMake older than 4.0 from your
  package manager (or `pip install 'cmake<4'`) and pass it with `--cmake /path/to/cmake`.

### 3.2 Build and install the module

Run it as the user that owns the Anope install (normally an unprivileged service account, not root).

Recommended: point it at the source tree you built Anope from. If that tree has its `build/` directory, the
module is compiled with exactly the settings Anope was:

```
./scripts/ns_restore-build-standard.sh --instdir /home/anope/services --src /home/anope/anope-2.0.17
```

No source tree any more? Let it download one (a plain build with default settings, so the version must match your
running Anope exactly):

```
./scripts/ns_restore-build-standard.sh --instdir /home/anope/services --version 2.0.17
```

Options: `--instdir DIR` (the install directory), `--src DIR`, `--version X`, `--cpp FILE` (module source, default
`src/ns_restore.cpp` next to the script), `--moddir DIR` (if your modules are not in `<instdir>/lib/modules`), `--cmake PATH` (use exactly this CMake),
`--no-fetch-cmake` (never download one).

The script copies `ns_restore.cpp` into `<src>/modules/third/`, builds `ns_restore.so`, and installs it into
`<instdir>/lib/modules/`. `--version` downloads over HTTPS from GitHub and does not verify a signature or checksum,
so prefer `--src` with a tarball you have checked.

### 3.3 Configure and load

Do section 2.4 (configure) with your own paths: `modules.conf` and `nickserv.conf` are in `<instdir>/conf/` and the
state file lives in `<instdir>/data/`. Then restart Anope however you normally do. The `NS_RESTORE:` lines appear
in `<instdir>/logs/`. The test in section 2.6 applies unchanged.

### 3.4 Upgrading Anope

Anope's own `make install` **deletes `<instdir>/lib/modules` before copying its modules back**, so a hand-installed
`ns_restore.so` is lost when you reinstall Anope. Two ways to avoid that:

- Keep `ns_restore.cpp` in `modules/third/` of every Anope source tree you build. It is then built and installed
  together with Anope. The build script already leaves it there for the tree you point `--src` at: for a new Anope
  version, unpack the new source, run the script with `--src` on it, then do your usual Anope build and install.
- Or just run the script again after each Anope install.

The `.so` must come from the same source and settings as the running Anope. Rebuild it whenever you rebuild or
upgrade Anope. Nothing warns you automatically on this layout.

### 3.5 Doing it by hand

The script is a convenience. Manually: copy `src/ns_restore.cpp` to `anope-source/modules/third/`, re-run `cmake`
(or `./Config`) in your build tree so it notices the new file, run `make ns_restore.so`, and copy
`build/modules/ns_restore.so` into the modules directory Anope loads from.

Notes:
- **Anope 2.0.x builds modules as C++98**; the source is written to compile that way, and it detects the newer
  timer and reload APIs automatically when built as C++11 or later (Anope 2.1.x).
- In Anope 2.1.x the config files and module names differ slightly from 2.0 (for example the protocol module is
  `inspircd`, not `inspircd3`). The `ns_restore` block and the two NickServ `command` lines are the same.

---

## 4. Configuration reference

Module block (`modules.conf`):

| Option | Default | Meaning |
|---|---|---|
| `window` | `5m` | How long after services (re)link that reconnecting users are accepted (at most 1 hour). |
| `maxdowntime` | `10m` | If services were down for longer than this, nobody is restored. `0` = never restore. |
| `ipv6prefix` | `64` | IPv6 addresses are compared on this prefix length. Must be between 48 and 128; anything else is replaced by 64. |
| `strictsharedips` | `no` | `yes` = also skip any IP that had more than one user connected when the link dropped, identified or not. Safer, but households with several devices will not be restored. |
| `restoreopers` | `no` | `yes` = also restore people who were IRC opers (`+o`) when the link dropped. |
| `restoreservicesopers` | `no` | `yes` = also restore accounts that are services opers. |
| `autoreconnect` | `no` | `yes` = stay up on an `ERROR` from the IRCd, watch for it coming back, and restart services in place if they do not relink (see above). |
| `reconnectprobe` | `5s` | How often to check whether the IRCd accepts connections again (1s to 5m; limited by Anope's main-loop speed). |
| `reconnectgrace` | `20s` | After the IRCd is back, how long Anope gets to relink on its own before services restart (minimum 5s). |
| `reconnectrestart` | `yes` | `no` = never restart services, only log. |
| `reconnectgiveup` | `0` | Exit if the IRCd has not returned after this long. `0` = wait forever. |
| `reconnectmaxrestarts` | `3` | At most this many in-place restarts per `reconnectrestartperiod`; after that services are left to Anope's own retry. `0` = no limit. Maximum 60. |
| `reconnectrestartperiod` | `30m` | The period for `reconnectmaxrestarts` (1 minute to 24 hours). |
| `exclude` | empty | Space-separated account names that are never restored. |
| `exemptips` | `127.0.0.0/8 ::1/128` | Addresses/ranges never restored (bouncers, gateways, loopback). |
| `database` | `ns_restore.db` | State file. Relative names live in the services data directory; absolute paths work too. |
| `notify` | empty | Space-separated **account names** that NickServ messages when the module needs a rebuild (section 2.7; only `ns_restore-build.sh` sets the flag). Empty = log only. |
| `rebuildflag` | `ns_restore.needs-rebuild` | The flag file `ns_restore-build.sh` writes and deletes. Relative names live in the services data directory. Leave it alone unless you also change the script. Not used with `ns_restore-build-standard.sh`. |

Anope cannot tell a netadmin from any other IRC oper; it only sees the oper user mode (`+o`). `restoreopers` therefore
covers all IRC opers.

User commands (need the `nickserv.conf` lines from section 2.4):

- `/msg NickServ SET RESTORE ON|OFF`: automatic identification after a restart for your own account (default on).
- `/msg NickServ SASET RESTORE <nick> ON|OFF`: the same, for an oper changing someone else's account.
- `NS INFO` shows the setting ("Restore after restart") to the account owner.

The state file is `ns_restore.db` in the services data directory (Ubuntu: `/var/lib/anope/db/`), mode 0600. It
contains nicks, account names and IP addresses, and is rewritten about once a minute and whenever the list
changes. The Ubuntu AppArmor profile for Anope already allows writing there.

---

## 5. Upgrading, rebuilding, removing

- **Source-built Anope (standard layout):** see section 3.4. Rebuild the module whenever Anope is rebuilt; remove by deleting `<instdir>/lib/modules/ns_restore.so`, `<instdir>/data/ns_restore.db`, the config block and the two `command` lines.
- **Anope package upgraded (Ubuntu / Debian layout):** the apt hook rebuilds the module straight afterwards. Anope is not restarted for you.
  Check with `sudo ns_restore-build.sh --if-needed` (silent if nothing is needed) and `ls -l
  /usr/lib/anope/modules/ns_restore.so`.
- **Module source changed:** `sudo ns_restore-build.sh --cpp /path/to/ns_restore.cpp`, then `systemctl restart anope`.
- **Reload without restarting Anope:** `/msg OperServ MODRELOAD ns_restore`. On a mid-run load or reload the module
  learns who is identified at that moment and ignores the saved file.
- **Remove:** `sudo ns_restore-build.sh --remove-hook`; delete the `module { name = "ns_restore" ... }` block and the
  two `command` lines; delete `/usr/lib/anope/modules/ns_restore.so` and `/var/lib/anope/db/ns_restore.db`; restart
  Anope.

Script options: `--if-needed` (only build if the Anope version or the source changed), `--cpp FILE`,
`--check` (build nothing; warn if a rebuild is due), `--install-hook`, `--remove-hook`. The script runs as root, so it deliberately ignores environment variables
(`NS_RESTORE_CPP`, `NS_RESTORE_DESTDIR`, `CMAKE` and so on) unless `NS_RESTORE_TESTING=1` is set, which is only for
development.

---

## 6. Troubleshooting

| Symptom | What to check |
|---|---|
| `apt-get source failed` | Enable `deb-src` (section 2.2) and `sudo apt update`. If it is already enabled, the source for a brand-new package version may not be published yet: try again later. The next apt run retries by itself. |
| NickServ tells me `ns_restore needs attention` | Section 2.7. Run `sudo ns_restore-build.sh`, then `sudo systemctl restart anope`. |
| `ns_restore-build-standard.sh`: `... does not exist. Is --instdir right` | `--instdir` must be the directory containing `lib/modules`. For a different layout pass `--moddir`. |
| `ns_restore-build-standard.sh`: cmake fails (`LOCATION` property, or "Compatibility with CMake < 3.5 has been removed") | Upstream Anope 2.0.x with CMake 4.x. Let the script fetch CMake 3.31, or pass an older one with `--cmake` (section 3.1). |
| Module vanished after reinstalling Anope from source | Anope's `make install` clears `lib/modules`. See section 3.4. |
| `cmake failed` / `build failed` | Install `build-essential cmake dpkg-dev`. The script prints the last lines of the log. |
| Anope won't load the module | Rebuild it for the installed Anope (`sudo ns_restore-build.sh`). A `.so` built for a different Anope version or settings will not load reliably. |
| Anope exits when InspIRCd restarts | Look for `Received ERROR from uplink` in the services log. Set `autoreconnect = yes`, or use the systemd drop-in if the process exits for another reason. |
| No `NS_RESTORE` lines in the log | Confirm the `module { name = "ns_restore" }` block is in `modules.conf`, and Anope was restarted after it was added. |
| Nobody is restored after a restart | Check the log for "services were down for about N seconds, longer than maxdowntime", an `exemptips` match (a bouncer or loopback address), shared-IP skipping, or that people reconnected after the window or from a new IP. |
| `unable to write ... ns_restore.db` | The Anope user must be able to write in the data directory (Ubuntu: `/var/lib/anope/db`, owned by `irc`). Check AppArmor with `journalctl -k | grep -i apparmor`. |
| `/NS SET RESTORE` says unknown command | The two `command` lines are missing from `nickserv.conf`, or Anope was not reloaded. |

