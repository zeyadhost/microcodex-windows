<p align="center">
  <img src="assets/microcodex-windows-splash.png" alt="MicroCodex running in a clean Windows terminal" width="82%" />
</p>

<h1 align="center">MicroCodex Windows</h1>

<p align="center">
  An ultra-lightweight coding agent that runs locally in your terminal — now with a native Windows port and a substantially smaller runtime footprint.
</p>

---

## Why this fork exists

This repository ports [MicroCodex](https://github.com/paoloanzn/microcodex) to native Windows. The Windows executable uses the Win32 and UCRT64 runtime directly: it does **not** depend on WSL, Cygwin, or the MSYS POSIX emulation runtime.

Common non-interactive shell builtins — including `echo`, `printf`, `sleep`, `pwd`, `true`, and `false` — are executed in-process. That avoids launching a memory-heavy compatibility shell for simple tool calls while preserving an external-shell fallback for richer scripts.

## Footprint

Measured with `make footprint` on Windows using the UCRT64 build:

| Measure | Budget | Result | Status |
|---|---:|---:|---|
| Stripped executable | 1024.0 KiB | **627.5 KiB** | PASS |
| Peak RSS: default model | 16.00 MiB | **2.58 MiB** | PASS |
| Peak RSS: parallel shell tools | 16.00 MiB | **2.58 MiB** | PASS |

Peak RSS is the largest result across three runs against the repository's mock server.

## Features

- One-shot prompts and an interactive terminal UI
- Local file, edit, glob, read, write, and shell tools
- Durable conversations with resume support
- Automatic context compaction
- ChatGPT OAuth sign-in, including device authorization
- Codex-compatible global instructions and filesystem skills
- Native Windows console input/output, process execution, OAuth callback handling, and filesystem behavior

## Quickstart on Windows

Install [MSYS2](https://www.msys2.org/), open an **MSYS2 UCRT64** shell, then install the native toolchain and dependencies:

```shell
pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-curl make
```

Clone and build:

```shell
git clone --recurse-submodules https://github.com/zeyadhost/microcodex-windows.git
cd microcodex-windows
make
```

This produces:

```text
build/microcodex.exe
```

Run it from the UCRT64 shell, or make the UCRT64 runtime DLL directory available on `PATH` when launching it elsewhere.

## Using MicroCodex

Sign in with your ChatGPT plan:

```shell
microcodex login
```

On a remote or headless machine, use device authorization:

```shell
microcodex login --device-auth
```

Start an interactive session or pass a one-shot prompt:

```shell
microcodex
microcodex "Find the failing test, fix it, and run the relevant test suite"
```

Choose the reasoning effort with `--effort` or `MICROCODEX_EFFORT`:

```shell
microcodex --effort high "Find the failing test, fix it, and run the relevant test suite"
```

Accepted values are `none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`, `ultra`, and `persistent`. The default is `medium`.

## Windows shell behavior

MicroCodex chooses the least expensive execution path that can run a command correctly:

1. supported simple shell builtins run directly inside MicroCodex;
2. richer POSIX-style scripts use `bash.exe` when available;
3. `cmd.exe` is the minimal-Windows fallback.

When bash is available, external scripts source the user's `.bashrc` without paying the startup and memory cost of a login shell, so exports and profile-managed `PATH` entries remain visible to tools.

> [!WARNING]
> MicroCodex is not a sandbox. Before starting the user's shell, it applies a lexical denylist that blocks forced file removal (`rm -f`/`rm -rf`), `git reset --hard`, forced `git clean`, `git checkout --`, disk-formatting tools, and shutdown commands. This guard is not a shell parser or a complete security boundary; commands that do not match the denylist and all file operations run with the same permissions as the MicroCodex process.

## Configuration

### Global instructions

Instructions for every project go in `$CODEX_HOME/AGENTS.md`, or `~/.codex/AGENTS.md` when `CODEX_HOME` is unset. `AGENTS.override.md` in the same directory takes its place when it exists. At most 32 KiB is used.

### Skills

MicroCodex discovers filesystem skills under `$CODEX_HOME/skills`, or `~/.codex/skills` when `CODEX_HOME` is unset. Each skill needs a `SKILL.md` with YAML frontmatter containing `name` and `description`.

## Development

```shell
make          # build
make test     # run the test suite
make footprint # measure executable size and peak memory
```

Some upstream tests exercise POSIX-only PTY and FIFO behavior; those semantics do not map directly onto native Windows console and filesystem APIs.

## Documentation

- [Test documentation](tests/TESTS.md)
- [Architecture and command-line reference](docs/README.md)
- [Upstream MicroCodex](https://github.com/paoloanzn/microcodex)

## License

This repository is licensed under the [Apache-2.0 License](LICENSE).
