# musl libc packages

These are the Debian `musl` and `musl-dev` binary packages for version
`1.2.6-2` on `amd64`, `i386`, `armhf` and `arm64`.  `scripts/build.sh`
extracts the headers, startup files and `libc.a` for the selected target and
links PocketPXE against them.  The host's glibc headers and startup files are
not used.

Source: Debian archive, `pool/main/m/musl/` (mirrored by
https://mirrors.sustech.edu.cn/debian/).

musl is Copyright (c) 2005-2020 Rich Felker and contributors, distributed
under the MIT license; see the `copyright` file installed by the packages.
