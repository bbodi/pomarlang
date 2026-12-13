# Contributing to pomarlang

Bug reports and pull requests are welcome. The language is before 1.0, so a change to the language itself
is best raised as an issue first.

## Build and test

Clone [tinygen](https://github.com/bbodi/tinygen) beside this repository, then:

```sh
make            # build/pomar, build/rt.o and build/pomar-lsp
make quick      # the fast suite, a few seconds: run it while you work
make test       # the full suite, several minutes: run it before you open a pull request
```

On Windows, `build.bat` builds the same three files with Visual Studio's `cl`.

## Before you open a pull request

- `make quick` passes, and `make test` for a change to the compiler or the runtime.
- `./build/pomar fmt --check std tools/lsp examples tour` prints nothing.
- New behaviour has a test: a program in `test/ok/` with its expected output, a file in `test/err/` for a
  new error, or a `_test.pmr` beside the std module.
- A change to pomar code follows [AGENTS.md](AGENTS.md), and a new `pub` name has a doc comment
  (`doc/guide.md`, *Doc comments and pomar api*).
- A change a user would notice has a line under `Unreleased` in [CHANGELOG.md](CHANGELOG.md).
- The compiler stays fast: `sh bench/run.sh` compares the compile time of 50,000 lines with your baseline.

Keep a pull request to one change. Say what it does, why, and how you tested it.

## How a pull request lands

This repository is published from another tree, one commit per release. An accepted pull request is applied
there and reaches `main` with the next publish, so GitHub shows it as closed, not merged.

## Reporting a bug

Use the bug report template. The output of `pomar doctor` and a small `.pmr` file that shows the problem
are what make a bug quick to fix.
