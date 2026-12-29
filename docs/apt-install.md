# DietPi LXDE installation and ACE lookups

The original macOS run spent 24m43s on DietPi's LXDE package transaction
(172 new packages), following separate audio and X server installs.
There were 22m19s left after APT reported fetching 65.7 MB. That includes
unpacking, configuration and triggers. Font cache regeneration alone took
about 90s. A second VM was active for part of that run. This observation
locates the delay but cannot serve as an isolated performance baseline.

## Offline comparison

CPU samples during library installation and Python setup showed repeated
ACE plan lookups. The change checks whether a block contains any adjacent
instruction kinds that could start a dictionary entry. Pinecone64 records
that result on decode and copies it into cached traces. A definite miss
skips the plan lookup. Every guest instruction still runs inside the VM.

The baseline includes the existing interpreter changes on the feature
branch. Only the ACE eligibility check differs in the second build.
These are elapsed seconds for a small subset of the installation.

| Run order | APT libraries | Python unpack | Python setup and check | Total |
| --- | ---: | ---: | ---: | ---: |
| 1. Baseline | 29.140 | 15.963 | 115.069 | 160.172 |
| 2. Filter | 27.185 | 17.169 | 111.249 | 155.603 |
| 3. Filter | 28.543 | 15.752 | 113.052 | 157.347 |
| 4. Baseline | 30.757 | 16.291 | 118.977 | 166.025 |

Mean time fell from 163.1s to 156.5s (4.1%). Both pairs improved, by
2.9% and 5.2% respectively. Python setup and verification took about 72%
of elapsed time in both builds. Unpacking varied in both directions.

The first baseline overlapped CPU sampling and a short build. The
reverse-order pair ran without either. Two runs per build on one Mac
provide preliminary evidence only. A complete LXDE install includes many
other scripts and packages. Its speedup and iPhone performance remain
unmeasured.

## Repeating the test

Use the macOS release build of PastelCore on Apple silicon, four emulated
cores, 1 GiB of RAM and an offline quick shell. Start each run with a
fresh 4 GiB card and empty ACE caches. The base image was DietPi 10.10.2
RPi234 ARMv8 Trixie (compressed SHA-256
`a4132df42c4758b79a388ebe2ece1dc9542f27182ad2f029e4e6362bc1d5372a`).

Stage the seven Debian Trixie archives in `/opt/bench` under their package
names with a `.deb` extension. Verify the archives against the arm64
Packages index. Versions used were libbrotli1 1.1.0-2+deb13u1 (already
installed), libfreetype6 2.13.3+dfsg-1+deb13u2, libpng16-16t64
1.6.48-1+deb13u6, libx11-data 2:1.8.12-1, libexpat1 2.9.0-1~deb13u1
and both Python packages at 3.13.5-2+deb13u5.

In the guest, mount tmpfs at `/tmp`, change to `/opt/bench` and export
`DEBIAN_FRONTEND=noninteractive`. Time each of the following lines using
host elapsed time between serial completion markers (about 100 ms polling
resolution). The runner uses slices of up to one million instructions
or 16 ms and runs one VM at a time.

```sh
apt-get -y install ./libbrotli1.deb ./libfreetype6.deb ./libpng16-16t64.deb ./libx11-data.deb ./libexpat1.deb
dpkg --unpack libpython3.13-minimal.deb python3.13-minimal.deb
dpkg --configure -a && python3.13 -V && find /usr/lib/python3.13 -name "*.pyc" | wc -l
```

Boot, preparation, `dpkg --audit`, sync and remount are outside the totals.
All four runs reported Python 3.13.5, counted 287 bytecode files and
completed the package audit with no findings.

## Full offline LXDE package install

This follow-up compares the previous release (including the ACE eligibility
check above) with three changes in Pinecone64 on
`feature/ace-expansion-and-simd-fixes`. Both runners linked the same
PastelCore, ARM64VizCore, device and Swift interpreter objects. Only the
release ARM64VizNative object differed.

- Mapped instruction dispatch caches the current block's exclusive end and
  checks the program counter and code validity at trace boundaries.
- The MMU caches the four possible translation context choices for address
  bits 63 and 55. It keeps frequently read fields together and sets up
  journal replay only when the shared translation epoch changes.
- The four-way trace cache checks a compact address index before loading
  complete trace records. Positive matches still require full validation.
  The index uses 8 KiB per emulated CPU.

### Measurement

The 190-package installation took 19m49s on the previous build and
17m26s with all three changes. Elapsed time fell by 143.2 seconds (12.0%).
The guest retired about 59.568 and 59.700 billion instructions respectively,
averaging 50.1 and 57.1 million instructions per second across all cores.

| Step | Previous (s) | Optimized (s) |
| --- | ---: | ---: |
| Start to APT package summary | 23.845 | 19.117 |
| Summary to first package selection | 48.593 | 42.825 |
| First selection through final unpack, including early Python setup | 633.880 | 553.331 |
| Remaining configuration and triggers | 482.836 | 430.678 |
| **Complete APT transaction** | **1189.154** | **1045.951** |

The intermediate times use the nearest serial output marker, polled about
every 100 ms. The first selection was poppler-data. Setup of libhwy1t64
immediately followed the final unpack. Within the times above, setup of
python3.13-minimal took approximately 112.5 vs 93.2 seconds, python3.13 took
124.7 vs 104.4 seconds, and font cache regeneration took 76.4 vs 68.4
seconds. Each interval ends at the next progress message.

### Setup and verification

The release runner used Pastel's quick shell on Apple silicon, four
emulated cores, 1 GiB RAM and the same DietPi image as above. It ran each
slice for at most one million instructions or 16 ms. On a disposable
8 GiB card with Fast APT settings, run `apt-get update`, then prepare
the common state inside the guest with the following commands.

```sh
export DEBIAN_FRONTEND=noninteractive LC_ALL=C
apt-get -q -y --no-install-recommends install alsa-utils xserver-xorg-core xserver-xorg-input-libinput xinit dbus-user-session xfonts-base
apt-get -q -y -o APT::Keep-Downloaded-Packages=true --no-install-recommends --download-only install lxde lxhotkey-plugin-openbox upower librsvg2-common
```

Sync, remount read-only and flush the card. Start each build with its own
copy of the card and empty per-core ACE caches. Disconnect Ethernet. Use
the same environment, mount tmpfs at `/dev/shm` and time the following
command from serial submission to completion.

```sh
apt-get -q -y --no-install-recommends --no-download install lxde lxhotkey-plugin-openbox upower librsvg2-common
```

Both installs returned zero, reported 190 newly installed packages,
passed `dpkg --audit` without findings and provided an executable
`/usr/bin/startlxde`. The resulting 490-entry package and version lists
from `dpkg-query -W` had identical SHA-256 digests
(`6f5f06df2bb80ac6583c251ae810dd8c6e26c3af3f016fbdabd814c88e1d2443`).
The checks and final storage flush were outside the timed command.

One serial pair, previous build first, measures the combined changes on
this Mac. It cannot isolate individual effects or predict iPhone timing.
This measures package installation only. The original 24m43s run used
DietPi-Software with 172 new packages, a live download and another VM
running for part of the test. The numbers are not directly comparable.
