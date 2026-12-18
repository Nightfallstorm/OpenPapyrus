# Contributing to OpenPapyrus

> **Papyrus scripter? Start here: [`unit-test`](unit-test/README.md).** You can contribute unit tests in Papyrus, with no
> C++ needed. The rest of this document is for engine (C++) changes.

OpenPapyrus is a re-creation of Skyrim's Papyrus script engine plus improvements on top of it, so
most of the rules below exist to keep the faithful port and the improved engine honest. Read
[`src/reference/README.md`](src/reference/README.md) and [`src/engine/README.md`](src/engine/README.md) before changing
anything under `src/`.

## Repository layout

| Path                                  | What it is                                                                                    |
|---------------------------------------|-----------------------------------------------------------------------------------------------|
| [`src/reference`](src/reference)      | `Source` namespace. The faithful re-creation of vanilla Skyrim SE 1.5.97. No improvements     |
| [`src/engine`](src/engine)            | `Engine` namespace. The improved engine. All deliberate changes from vanilla live here        |
| [`src/hook`](src/hook)                | Hooks that install the engine into the game (`USE_REFERENCE_VM` in `hooks.h` picks which one) |
| [`src/script`](src/script)            | The native Papyrus API (`PapyrusVM`) and its script sources                                   |

`engine` and `reference` are independent: neither may call into the other.

## Development workflow

### Commit messages

This project uses [Conventional Commits](https://www.conventionalcommits.org/). Nothing enforces it yet, but history is
kept readable by it.

**Commit format:** `<type>(<scope>): <subject>`, with the scope optional.

| Type       | Use for                                                            |
|------------|--------------------------------------------------------------------|
| `feat`     | A new improvement or a new behavior in the engine                  |
| `fix`      | A bug fix, in the engine, the port or the hooks                    |
| `perf`     | A change that makes something faster with the same behavior        |
| `refactor` | Restructuring with no behavior change                              |
| `docs`     | Documentation only                                                 |
| `build`    | Build system, presets, dependencies                                |
| `chore`    | Version bumps and other housekeeping (`chore: 1.1.0`)              |
| `revert`   | Reverting an earlier commit                                        |

**Examples:**

```
feat(vr): pause non-playroom scripts in the VR Playroom
fix: pin copy of scripts, objects, arrays when erasing
docs: update docs for GC bug fix
```

Put the *why* in the commit body when it is not obvious, especially for a fix that mirrors a vanilla address or
behavior. Include the address you compared against when there is one.

### Pull request workflow

1. **Fork and branch** from `main`
2. **Make changes** and commit using the format above
3. **Update docs** that the change touches (see [Documentation](#documentation))
4. **Open a pull request** against `main` that says what changed, what you compared it against, and how you tested it
5. **Squash merge**: the squashed commit title should follow the commit format

### Versioning

Versions are bumped by hand, in a separate commit: change `set(VERSION x.y.z)` in [`CMakeLists.txt`](CMakeLists.txt)
and commit it as `chore: x.y.z`. Contributors do not need to bump the version in their pull requests; the maintainer does
it when cutting a release.

## Code style

- Follow [`.clang-format`](.clang-format) and [`.editorconfig`](.editorconfig)
- The project is C++20
- Keep lines readable
- Use `LF` line endings. `.gitattributes` normalizes them
- Match the names, structure and comment style of the code around you

### Comments

Outside of divergence logic (see below), comments should be kept reasonable. They should explain the *why*,
not the *how*. While there's no hard rule on comments, a general rule of thumb is "if this code is non-obvious to
other people, I should explain why its there"

## Keeping `engine` and `reference` in sync

This is the rule that matters most in this repository. The full version is in each folder's README; in short:

- A **deliberate change from vanilla** (an improvement, a tweak, a hardening) goes in `engine` only, marked with
  `DIVERGENCE:`
- Anything else goes in **both** folders, as close to identically as possible, including comments and spacing: a bug in
  the port that vanilla does not have, a readability restructure with identical behavior, a corrected name, type or comment
- If a change in `engine` is not marked `DIVERGENCE:`, the same change should exist in `reference`
- `reference` never gets improvements

### Marking a divergence

Mark every diverging change in `engine` with a comment in this format:

```c++
// DIVERGENCE: <What the diverging change is>
/*
 * Diverging logic
*/
```

For any significant divergences, where a lot of logic is expected to run in specific places, consider splitting out
a separate class first for that logic. 

As `engine` continues to diverge from `reference`, it is important to keep the
differences in the files directly to a minimal, only what is needed to achieve the diverging logic with anything that
can run in a separate class/function, split into a separate class/function.

A divergence is also documented in two more places. A pull request that adds or changes one should touch both:

1. The **Improvements/Changes** section of [`src/engine/README.md`](src/engine/README.md)
2. The **Changes from the vanilla engine** list in the root [`README.md`](README.md)

Note that these READMEs are expected to change towards a more Wiki-style list in the future, so this is temporary

## Testing

There is no CI yet, so changes are verified by running the game. State in your pull request what you ran and what you
saw. Papyrus unit tests live in [`unit-test`](unit-test/README.md), see its README for running them and adding new ones.

- **Run the game** with the plugin installed. For engine changes, compare against vanilla when you can
- **Papyrus behavior changes**: Where possible, add a unit test in [`unit-test`](unit-test/README.md) that exercises the path, run it under
  vanilla and under OpenPapyrus, and report both. Several of the compatibility lists exist because of exactly this kind of
  comparison. If unit test is infeasible for the change, validate that the existing test suites have no regressions when ran
- **Performance changes**: include before and after numbers, and say how they were measured
- **`reference` changes**: the reference engine can be selected with `USE_REFERENCE_VM` in
  [`src/hook/hooks.h`](src/hook/hooks.h). Set it to `true` and make sure the game still behaves like vanilla before
  you change it back. Do not commit with it changed

The unit tests cannot cover everything, so manual testing, and documenting in the PR what was tested, is still
required to validate working behavior

## Documentation

Update documentation in the same pull request as the change:

- [`README.md`](README.md): the user-facing list of differences from vanilla
- [`src/engine/README.md`](src/engine/README.md): how each improvement works, its limits and its code locations
- [`src/reference/README.md`](src/reference/README.md): only when the port's goals or exceptions change

The improvements are expected to migrate to a Wiki-style list in the future, so this is temporary

## Questions?

Open an issue for questions about contributing or the development workflow.
