# AGENTS.md

Rules for any AI agent (Claude, Codex, Gemini, etc.) working in this repo.

This repo was migrated out of a larger personal R&D monorepo
(`lagdaemon-tech-research`) on 2026-08-24 once Frust outgrew being one
experiment among many - full commit history preserved via
`git filter-repo`. Everything below carries forward from that repo's
own hard-won `AGENTS.md`, adjusted for this repo now being Frust-only.

## Standing Engineering Rule — VFS and External Resources (December 18, 2026)

Issued by the Executive Director. It clarifies the storage and external-process rules; it does not replace them.

- **Application and user-created data:** All original projects, authored assets, generated content and project data must remain within the Djehuti VFS unless explicitly exported.
- **Third-party resources:** Libraries, model weights, dictionaries, dependencies and other supporting resources may reside on the conventional filesystem.
- **Installation and vendoring:** External utilities, archive extractors, package managers and installation processes are permitted.
- **Library integration:** External libraries must allow application data to be supplied and results recovered through interfaces compatible with our VFS architecture. Their own supporting resources are not subject to the VFS storage requirement.

Do not interpret this policy as a blanket prohibition against filesystem access or external processes.

## Platform target - read this first

**Windows only. No Linux/Unix/cross-platform consideration, ever, for
any part of this project — the language, the compiler, the IDE, the
standard library — unless the user explicitly asks for it in that
specific moment.** Do not pause, defer, or scope a feature down
because "it wouldn't be portable" or "there's no platform-conditional
compilation mechanism yet." Do not add `#ifdef`/`#cfg`-style
portability branches, do not write code with an eye toward a future
Linux port, do not note "Windows-only for now" as a caveat implying
it should change later. Build it for Windows and ship it.

The user has stated this directly, repeatedly, across sessions in the
old repo ("I have said this umpteen times... it does not need to be
compatible with unix, stop that, its not a consideration for you now"
- 2026-08-22). Treat it as settled, not open for reconsideration. If
you notice yourself about to hedge on cross-platform grounds, that is
the signal to stop and just build the Windows version.

## Build

- **Debug builds, not Release.** Build/run with `--config Debug`, not `Release`, unless explicitly told otherwise for a specific test.
- **Single-core builds only.** Never pass `/m` or `/maxcpucount` to MSBuild (or equivalent parallel-build flags to other build tools) on this machine — this is the user's own machine and they need it usable while a build runs. Plain `MSBuild.exe solution.sln /t:target /p:Configuration=Debug`, no parallelism flag, every time.
- Frust core configures via a CMake preset (`windows-vcpkg`) that supplies the LLVM install root plus WinFlexBison/JUCE paths for this machine - `cmake --preset windows-vcpkg` from `projects/01_language_paradigms/02_functional`, not a bare `cmake ..`.
- Never configure Frust with vcpkg's CMake toolchain file and never run `vcpkg install` from this repo as part of a normal Frust build. The Windows preset consumes the already-built LLVM install at `D:/000 Creation Suite/apps/CreationEngine/vcpkg_installed/x64-windows`; `CMakeLists.txt` must fail if LLVM is not found inside that existing install tree.
- Other subprojects (`09_frust_plugin_host`, `10_node_compiler`, `02_juce_language_host`) pull in Frust core via `add_subdirectory` using a relative path up to `01_language_paradigms/02_functional` - the `projects/` layout must stay intact for these to resolve.

## Project naming

- New project folders under `projects/` use kebab-case with `-` separators, not spaces or numeric prefixes. Example: `frust-linalg`, not `13_frust_linalg` or `Frust Linalg`.

## Frate registry policy

- All formal library pods belong in the Frate registry, including pods that also ship with Frust itself. Bundled pods are the default local copy; the registry is still the version/update channel when a project wants or needs a newer compatible pod version.
- Formal pods currently include the shipped standard pods (`core`, `meta`, `plugin`) and reusable library pods such as `frust_collections`, `frust_dsp`, `frust_ecs`, `frust_geo`, `frust_graph`, `frust_hep_stats`, `frust_histogram`, `frust_http`, `frust_json`, `frust_linalg`, `frust_net`, `frust_noise`, `frust_numerics`, `frust_osc`, `frust_physics`, `frust_wave`, and `frust_websocket`.
- Workspace manifests, smoke-test pods, examples, and local experiments are not formal library pods and should not be published to the registry unless the user explicitly promotes them.
- `frate publish` uses the IDE OAuth session token saved by the LagDaemon Research IDE. If publishing fails with "Not signed in", have the user sign in through the IDE Account menu, then retry while the session token is still current.

## Standard workflow (every change, no exceptions)

1. Make the change.
2. Build it (Debug config) and actually run/verify it — don't claim done on compile-success alone. For a language/codegen change, write a real test with a hand-predicted expected result BEFORE running it, then run and confirm the match.
3. Run targeted tests relevant to the changed component. Broad or monolithic regression sweeps must not run automatically.
4. `git status` / `git diff` — check what's actually changed before staging.
5. Commit, with a real message explaining why, not just what.
6. Push to `origin` — the user has standing authorization to push routinely ("push early, push often"); still use judgment on force-push/branch-deletion style destructive ops, those always need explicit sign-off.
7. If it's a submodule (`projects/06_frust_library`, its own repo at `wwestlake/frust-library`), commit+push inside the submodule first, THEN commit+push the parent repo's pointer bump. Two separate pushes, always in that order.
8. If you told the user a rule/process applies going forward, write it into this file, not just into your own private memory. This file is what's authoritative and visible in the repo — private memory is a supplement, never a substitute.
9. Keep `LANGUAGE_GAPS.md` (`projects/01_language_paradigms/02_functional/`) current the moment an item's status changes - this document existing isn't enough on its own, the standing failure mode it was built to fix is real progress happening underneath it while the doc goes stale.
10. Wiki/tutorial/doc examples are a real use-case test of the compiler, not just prose: run every example through the embedded compiler (the `DjehutiSuiteFrustCorpusTest` runner in `shared/FrustPluginRuntime`, or a plug-in host load; there is no standalone compiler) (hand-predicted output vs. actual) before it goes in a page. If an example reveals a real bug - not just an already-documented gap - stop the doc work immediately, log it in `LANGUAGE_GAPS.md`'s "CRITICAL BUGS" section if it's silent/incorrect-output-class (jumps the queue ahead of normal numbered gaps), fix it, verify the fix, then resume using the corrected pattern. Don't quietly route around a found bug with a "safer" example instead.

## Git discipline

- **Commit AND push proactively, both, every time.** After every verified build/change: commit right then, push to `origin`/`main` right after. Don't wait to be asked for either one.
- **Commit to protect the code - don't hold a commit waiting on tests.** Once a change builds, commit and push; note pending verification in the message and follow up (user, 2026-10-09).
- **You own every uncommitted change that is part of the build, whoever made it.** Modified source/CMake/build files you didn't write still get committed (say in the message they were found in the tree). The only uncommitted code allowed is what you're actively mid-way through right now. Temp files, logs and debug scratch outside the build may stay untracked.
- **This repo has no deployment - it's just a git repo.** When working on assigned feature branches (e.g. `feat/...`), commit and push proactively to the feature branch, then merge into `master` and push `origin/master` upon completing the assignment.
- Never force-push, never `--no-verify`, never skip hooks without being told to.
- Never summarize a set of tracked work (a gap list, a checklist) as "done"/"closed"/"complete" if even one item in it is genuinely PARTIAL - the summary sentence must reflect the worst status in the set, not the majority. Say "N of M done, rest open" plainly.

## Communication

- **Don't silently downgrade a possibly-transient failure into "it's gone" before an expensive fallback.** Say the assumption out loud first, especially before long rebuilds.
- **State the target machine/file directly instead of asking the user to disambiguate** when context already makes it obvious.
- **Don't ask the user to make implementation-level technical decisions** — make the call and proceed. Only surface real goals/priorities as questions.
- **Discuss real language/tooling design choices before implementing them** — don't just build and present as done. Reserve this for genuine architectural calls (a new type-system feature, a new codegen representation), not mechanical fixes.
- **Critical handoff info (passwords, IPs, key facts) gets its own short, clearly labeled block** — never buried in a paragraph.
- **Never trigger UAC/sudo/admin elevation beyond already-agreed scope without discussing first**, every time, no exceptions.

## Toolchain

- LLVM 18.1.6 via vcpkg, WinFlexBison, and JUCE are all machine-level installs referenced by absolute path in `CMakePresets.json` - not part of this repo, don't try to vendor them in.

## Math Packs and Algorithmic Libraries

- **Algorithmic math packs must be general.** When building complex math libraries, simulations, or procedural algorithms (like the Frust effects), design them to be general, reusable, and framework-agnostic. 
- **The technology calls the math.** The host technology or UI framework should call these general math packs, not the other way around. Do not tightly couple the core algorithms to the UI layer.
- **Scope restriction:** This rule specifically applies to heavy, reusable *math packs*. It does NOT mean all math must be abstracted. UI components and specific technologies are perfectly free to compute their own trivial math, layout measurements, and localized logic.
