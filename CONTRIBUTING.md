# Contributing

Thanks for helping!

AI-assisted contributions are very welcome. They're the norm here.

## Ground rules

- **Safety changes need extra care.** Anything that touches the approval path, capabilities, the G-code checks or file
  access ([docs/safety.md](docs/safety.md)) must keep "an agent cannot start a print without a person" true, and needs a
  test that proves it.
- **Do not claim what you did not verify.** If a driver call was only tested against a fake, say so in its docs, as the
  CC2 driver does.

## Workflow

All changes, including agent-written ones, go through a pull request against `main`.

1. Branch from the latest `main` and group related changes into a few meaningful commits.
2. If `main` has moved, rebase onto it or merge it into your branch.
3. Push your branch and open a PR for review. If you use T3 Code, link the PR to the thread so you can follow checks
   and review feedback there.

## Development setup

You need `make`, Clang 19+ (GCC 15+ also builds it) and the development files of OpenSSL and OpenCASCADE 7.9.
`make check` also needs `clang-format`, `clang-tidy` and GCC.

```sh
cd server
make -j                         # debug build, in build/debug
make test                       # every test, all against fakes, with the sanitizers
make check                      # formatting, clang-tidy and a GCC build, all without warnings
```

`make help` lists the rest, such as testing one component.

`physical-server run --demo` starts the API with in-memory fakes and no hardware. For the real thing you need OrcaSlicer
(see [server/docs/install.md](server/docs/install.md)). After changing anything under `server/`, re-run
`server/deploy/install.sh --enable` so a locally installed service matches the code; it never overwrites `server.toml`.

## Trying it in a realistic project

If you can, try your change with an agent in a real project or a scratch project outside this repository.
Testing here can be misleading because the agent reads this repository's own rules.

## Adding a printer

Write a plugin ([protocol](server/docs/device-plugin-protocol.md), with a working example in
`server/tests/golden/device/plugin.py`) or a compiled driver implementing the device standard in
`server/src/device/device.h`. Document honestly which calls you verified on hardware and which only against a fake.
