# KOS patches

Fixes the projects need in KallistiOS 2.3 and kos-ports. Every project builds
against all of them, and release CI applies the lot to its pinned SDK
(`.github/scripts/fetch-sdk.sh`).

```sh
tools/kos/apply-patches.sh --check   # report what the installed SDK is missing
tools/kos/apply-patches.sh           # apply it
make -C "$KOS_BASE"                  # rebuild KOS, then relink projects
```

The script reads `$KOS_BASE` and `$KOS_PORTS` (sourcing the installed
`environ.sh` when they are unset), or takes both trees as arguments. It skips
patches that are already in, and changes nothing if one matches neither way.
After the kos-ports patch, rebuild the ports it touches (they install into
`$KOS_BASE/sysroot`):

```sh
make -C "$KOS_PORTS" rebuild-mbedtls rebuild-curl rebuild-stb_image
```

| Patch | Fixes | Upstream |
| --- | --- | --- |
| `kos/kos-bba-rx-consumer.patch` | BBA receive polling and the RX worker could both claim a packet, delivering it twice | Not filed: this fix can leave packets waiting for the next interrupt, so it needs rework first |
| `kos/kos-dhcp-fast-retry.patch` | A lost first DHCP DISCOVER was resent after 4 s, so bringing up the network took 7-12 s on the console; backs off from 1 s. Also keeps the REQUEST when a second OFFER arrives | Second OFFER: issue [#1573](https://github.com/KallistiOS/KallistiOS/issues/1573). The 1 s retry stays local (RFC 2131 says about 4 s). PR [#1564](https://github.com/KallistiOS/KallistiOS/pull/1564) fixes other DHCP bugs |
| `kos/kos-maple-timeout-dequeue.patch` | A VMU (or SIP, Dreameye, reset) command that timed out left its frame on the maple queue, so the next use of that device asserted `!frame->queued` and the console aborted; a write timing out before its frame was sent counted as done | Not filed yet |
| `kos/kos-ppp-lifecycle.patch` | `ppp_shutdown` left its receive thread running into the freed modem buffers, and `net_init` set up no sockets without an Ethernet adapter; a modem send could also spin forever. Every dial-up project needs it | Issues [#1570](https://github.com/KallistiOS/KallistiOS/issues/1570) (shutdown) and [#1571](https://github.com/KallistiOS/KallistiOS/issues/1571) (`net_init`); no PR yet |
| `kos/kos-tcp-upload-window.patch` | Send-window bugs: retransmits moved SND.NXT backwards, pure window updates were dropped, and a full window still got a stray byte per `send` | Not filed: needs a standalone repro first. Upstream fixed the unsigned wrap and sends queued data when an ACK makes room (`52ef0ef0`) |
| `kos-ports/kos-ports-kos23.patch` | mbedTLS had its platform entropy source disabled though KOS 2.3 has `/dev/urandom`; stb_image only built with G++, and unpacked with GNU `install` | Not filed |

`projects/common/vmusave.h` still pads saves itself, from when `vmufs_write`
padded from past the buffer; upstream fixed that
([#1574](https://github.com/KallistiOS/KallistiOS/pull/1574)) from `d335eed2`,
fs_vmu's packaged-file sizes ([#1575](https://github.com/KallistiOS/KallistiOS/pull/1575))
from `6b1248c`, and the swapped channels in `snd_pcm16_split`
([#1557](https://github.com/KallistiOS/KallistiOS/issues/1557)) from `846b1d22`.

Patches apply in name order. Drop one once the pinned SDK has its fix; the
keyboard attach, TCP orphan reset and TCP poll-lock fixes went upstream
(KallistiOS#1537, #1551, #1550) and were dropped with the move to master
`e7ab1a2`, and the maple receive-buffer cache fix (#1576) with the move to
`d81aa3f`.

## KOS at another commit

`tools/kos/kos-at.sh` builds KallistiOS at any upstream commit, branch, tag
or pull request beside the installed SDK, unpatched unless `--patched` adds
the patches here. The installed tree is never touched.

```sh
tools/kos/kos-at.sh 368a2eb                    # build it, print its path
tools/kos/kos-at.sh --patched master           # upstream master (fetched now) plus our patches
tools/kos/kos-at.sh pr/1576 -- make -C projects/apps/kos-test auto-flycast
                                               # run a command with that SDK's environment
```

Trees live in `~/.local/share/dreamcast/kos-at/<sha7>` (or `<sha7>-patched`),
as worktrees of one partial clone of upstream, and are reused: a first build
takes about 10 s, a rerun well under a second. Each gets an `environ.sh` from
that commit's own sample with the installed toolchain, and shares the
installed SDK's `sysroot` (its kos-ports libraries) unless the commit predates
KOS keeping ports there. Only the
kernel, addons, `bin2c` and `genromfs` are built: the other host utils want
libpng and libjpeg on the Mac. To drop one, `rm -rf` it, then
`git -C ~/.local/share/dreamcast/kos-at/kos.git worktree prune`.

KOS_Test takes it as `make <target> KOS=<ref>` (`KOS_PATCHED=1` for
`--patched`); see its README.

## Moving the pin

CI builds against the KallistiOS commit in `.github/workflows/release.yml`
(`KOS_COMMIT`), currently master `bc311e9`. The weekly
[KOS canary](../../.github/workflows/kos-canary.yml) builds every project
against the newest master with these patches and fails when one has gone
upstream (drop it), no longer applies, or a build breaks; its summary says
how far master has moved. To move:

```sh
git -C "$KOS_BASE" checkout -- . && git -C "$KOS_BASE" fetch origin
git -C "$KOS_BASE" checkout --detach <commit>
tools/kos/apply-patches.sh                     # after deleting patches now upstream
make -C "$KOS_BASE/kernel" clean all && make -C "$KOS_BASE/addons" clean all
git -C "$KOS_PORTS" checkout -- . && git -C "$KOS_PORTS" fetch origin
git -C "$KOS_PORTS" checkout --detach <commit> # KOS_PORTS_COMMIT; then apply-patches.sh again
make -C "$KOS_PORTS" rebuild-zlib rebuild-mbedtls rebuild-curl rebuild-stb_image
```

KOS and kos-ports move together: since KOS `88e9a589` and kos-ports `cb80771`
the ports build from one top-level Makefile and install into
`$KOS_BASE/sysroot`, and neither side works with the other's older layout.

From `f4044a7d` KOS leaves `basename` and `dirname` to newlib, so curl stops
linking (`undefined reference to basename`) with a compiler older than
kos-chain's `4752d32f`. Same GCC, so rebuilding newlib alone is enough (about
a minute, in `$KOS_BASE/utils/kos-chain` after moving the checkout):

```sh
rm -rf newlib-4.6.0.20260123                   # unpatched again from the tarball
PATH="$KOS_CC_BASE/bin:$PATH" make -o build-gcc-pass1 build-newlib-only
PATH="$KOS_CC_BASE/bin:$PATH" make -o build-newlib-only fixup-newlib
```

CI's `TOOLCHAIN_IMAGE` has to move with it.

Compare `environ.sh` with the new `doc/environ.sh.sample` first: upstream
moved `environ_base.sh` to `env/` and added `KOS_TOOLCHAIN` for `e7ab1a2`.
Then set `KOS_COMMIT`, rebuild every project, and run the Flycast suites.
Before it ships, A/B the console benchmarks on the old and new SDK (`make
hwbench` in DreamKarts, Totally Bazaar and PICO-8 Player): Flycast timings
don't reflect the hardware.
