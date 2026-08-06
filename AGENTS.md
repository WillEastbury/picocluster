# AGENTS.md

Guidance for AI coding agents (and humans) working in this repository.

## Repository shape

picocluster is a small C codebase organised by binary:

```
picocluster/
├── picowald/      # UDP WAL daemon + libpicowal.a
├── picoproxy/     # SNI/Host TCP forwarder + TLS offload
├── picohost/      # Root supervisor + HTTP control plane (Unix socket)
├── picoctl/       # CLI client
├── picocert/      # Pure-C Ed25519 X.509 generator
├── pwtls/         # Builds lib/libpwtls.a from ../metalserver crypto + tls
├── lib/           # libpicowal.a, libpwtls.a (build output)
├── bin/           # binaries (build output)
├── tests/         # *.sh e2e suites + tiny C test helpers
├── scripts/       # operator helpers (not part of the build)
├── docs/          # design notes
├── Makefile       # top-level — recurses into each component
└── README.md
```

Each in-repo component has its own `Makefile` and `src/` directory. The
top-level `Makefile` orchestrates them, builds the `picoweb` capsule
binary from the sibling `../metalserver` checkout, and builds
`bin/picopod` from the sibling `../picopod` checkout.

## Non-negotiables

These are house rules. Violating them is the fastest way to get a
change reverted.

1. **No third-party runtime dependencies.** No OpenSSL, no mbedTLS,
   no libuv, no libevent, no JSON-C, no YAML libraries. The only
   things `picoproxy` / `picohost` / etc. may link against are
   libc and our own static libs (`libpicowal.a`, `libpwtls.a`).
   `openssl`, `nc`, `curl` may appear in **tests** as external
   clients — never in production binaries.

2. **No heavyweight containers.** A normal capsule is a Linux process
   running under a dedicated UID. No Docker, no podman, no runc, no
   containerd, no OCI image pulls, no overlayfs, no CNI. The only
   allowed namespace exception is `picopod`: one process, one prebuilt
   store-only ZIP rootfs, user/pid/mount/uts/ipc namespaces, then
   `pivot_root` + `execve`. Do not expand this into pods, layers,
   registries, Containerfiles, or multi-process orchestration.

3. **No YAML.** Capsule definitions, routes, secrets — everything
   persistent — is a **card in a deck inside picowald**. The cluster
   is self-hosting.

4. **Linux only.** Use `epoll`, `splice`, `SO_REUSEPORT`,
   `setresuid`, `PR_SET_NO_NEW_PRIVS`, `closefrom`. Don't add
   portability shims for BSD or macOS. WSL Ubuntu is the dev env.

5. **Card size = filesystem sector size by default** (typically
   4 KiB on Linux). On Pico W (in metalserver) it stays at 508 B for
   flash speed. Don't change this without a written reason.

6. **Static linking.** Each binary is one self-contained file you
   can scp to a host. No `.so` runtime hunting.

## Build / test workflow

From the repo root:

```sh
make             # everything
make test        # run all six e2e suites
make clean
```

To rebuild just one component:

```sh
make -C picoproxy
```

When metalserver headers change, also rebuild `libpwtls.a`:

```sh
make -C pwtls clean && make -C pwtls
```

To rebuild just the scratch-rootfs runner from the sibling repo:

```sh
make -C ../picopod BIN_DIR=$PWD/bin
```

### Running a single e2e

```sh
bash tests/e2e_offload.sh
```

Tests print `PASS` / `FAIL` and exit non-zero on failure. They
clean up their own processes; if you Ctrl-C mid-run you may need
to `pkill -f bin/picoproxy` etc.

## Environment notes

- Source lives on a Windows filesystem at `C:\source\picocluster`
  and is built from WSL Ubuntu at `/mnt/c/source/picocluster`.
- The `create` file tool emits CRLF line endings. **Always** run
  `sed -i 's/\r$//' <file>` on any shell script you create before
  invoking it, or `bash` will fail with cryptic errors.
- PowerShell mangles complex bash heredocs and escapes. For
  multi-line bash, write a script to disk first and then
  `wsl bash /path/to/script`.
- The sibling `../metalserver` checkout is required for builds.
- The sibling `../picopod` checkout is required for `make all`,
  `make test`, and picopod-backed capsules.

## Coding style

- Plain C99. Prefer `static` for file-local functions.
- Error returns: `0` on success, `-1` on failure, `errno` set.
  For control-plane functions, return a negative `-EFOO` style
  code where useful.
- No global state if a struct + handle will do.
- Headers in `<component>/src/`. No installed headers — these
  binaries are not a library.
- Use `assert` for invariants, not for input validation.
- Allocate once at startup where possible; avoid `malloc` on the
  hot path. Engine pools, arenas, fixed slabs are the pattern.
- One `#include` block per file: system headers, then our headers.
  Sort within each block.

## Changing upstream metalserver

If a change requires touching `../metalserver/userspace/{tls,crypto}/`:

1. Make the change minimal and self-contained.
2. Verify picocluster's `make test` is still green.
3. Open a PR against `WillEastbury/picoweb` with a clear "why
   downstream needed this" explanation.
4. Land it before merging the picocluster-side consumer change.

Example: PR
[WillEastbury/picoweb#50](https://github.com/WillEastbury/picoweb/pull/50)
renamed `crypto/cpuid.{c,h}` → `pw_cpuid.{c,h}` because the old
name shadowed GCC's system `<cpuid.h>` whenever a downstream
consumer added `crypto/` to its include path.

## What to do when a build breaks

1. Run `make clean && make` from the root. Stale `.o` / `.d` files
   are the #1 cause of mystery linker errors when headers move.
2. Check `pwtls/` — if you added a new `.c` to metalserver's
   `userspace/tls/` or `userspace/crypto/`, you probably need to
   add it to `pwtls/Makefile`'s source list.
3. If `__get_cpuid` / `__cpuid_count` are undefined, you have a
   header-shadow bug like the one fixed in metalserver PR #50.
4. If TLS-offload tests hang at handshake, check that the cert's
   key is PKCS#8 v1 / RFC 8410 Ed25519 (what `picocert` emits).
   Other formats won't parse in `cert_extract_ed25519_seed`.

## Commit hygiene

- One logical change per commit.
- Conventional-ish prefixes: `feat:`, `fix:`, `docs:`, `test:`,
  `build:`, `refactor:`, `chore:`.
- Reference the PR or issue in the body when relevant.
- Include the `Co-authored-by: Copilot <...>` trailer when an
  AI agent did meaningful work on the change.

## What lives where (cheat sheet)

| If you want to...                          | Look at...                          |
|--------------------------------------------|-------------------------------------|
| Add a new card type                        | `picowald/src/`                     |
| Change SNI routing                         | `picoproxy/src/main.c` route_lookup |
| Change TLS handshake behaviour             | `../metalserver/userspace/tls/`     |
| Add a `picoctl` subcommand                 | `picoctl/src/`                      |
| Change capsule spawn / hardening           | `picohost/src/supervisor.c`         |
| Change zip-rootfs namespace execution       | `../picopod/src/main.c`             |
| Change cert format                         | `picocert/src/picocert.c`           |
| Change control-plane replication / consensus | `picowald/src/raft.c` (+ `raft.h`, `docs/control-replication.md`) |
| Change the picohost↔picowald cluster channel | `picowald/src/raft_ctrl.c`, `picohost/src/cluster_link.c`, `picowald/include/cluster_ctrl.h` |
| Add a new e2e test                         | `tests/e2e_*.sh`                    |

## Asking for help

If a change is non-trivial, write the plan first, get it critiqued,
then implement. The failure mode to avoid is "patch until the test
passes" — this codebase rewards reading the adjacent code first.
