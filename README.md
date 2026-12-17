# Dylib Studio

A native SwiftUI iOS app for creating, editing, compiling and exporting real
iOS dynamic libraries (`.dylib`). Projects are authored on the device, compiled
and linked on a macOS GitHub Actions runner with the Apple toolchain, and every
returned artifact is verified on-device as a genuine arm64 Mach-O dynamic
library before it is kept.

## What it is

- **A dylib IDE for iOS** — projects, a native code editor, a build pipeline,
  an artifact manager. Not a terminal, not a Linux environment. There is no
  user-facing shell anywhere in the app.
- **Real builds** — Apple Clang and the iOS SDK run on a macOS runner; the app
  shows live stages, compiler output and diagnostics taken from the actual run.
  Nothing is simulated, and nothing is ever labelled a dylib that is not a
  verified Mach-O `MH_DYLIB` for arm64.

## How a build works

1. **Validate project** — names, sources, output name, deployment target.
2. **Check source files** — every file present, UTF-8, non-empty sources.
3. **Resolve dependencies** — frameworks and flags (shell-safe characters only).
4. **Prepare build configuration** — `dylibstudio/manifest.json`, the generated
   `dylibstudio/build.sh` (and a Makefile or CMakeLists.txt for those modes).
5. **Upload** — the payload is committed to a `dylibstudio/<build id>` branch
   through the GitHub Git Data API and a `workflow_dispatch` run is triggered.
   The workflow file is provisioned by the app; nobody edits YAML.
6. **Compile with Apple Clang + iOS SDK** and **link a genuine Mach-O dylib** —
   the runner prints `dylibstudio: stage=compile` / `stage=link` markers that
   the app reads back from the job log as real progress.
7. **Inspect** — `file`, `otool -hv`, `otool -L`, `codesign -dv` become the
   build report.
8. **Download** — the artifact zip from the Actions API is unpacked with the
   built-in ZIP/DEFLATE reader.
9. **Verify Mach-O** — the on-device parser checks magic, `MH_DYLIB`, arm64,
   install name, minimum OS and dependent libraries.
10. **Save** — dylib, report and log land in the Artifact Manager with export,
    share, compare and delete.

## Repository layout

```
DylibStudio.xcodeproj/    Xcode project (one app target + local package)
DylibStudio/              SwiftUI application
  App/                    entry point, app model, theme (Liquid Glass)
  EnvironmentSetup/       first-launch wizard and its runner
  Dashboard/              home dashboard
  Projects/               project management
  Editor/                 native code editor (UITextView + gutter)
  BuildSystem/            build coordinator and progress UI
  BuildConfiguration/     build configuration UI
  GitHubIntegration/      Keychain token store, connect, build history
  ArtifactManager/        artifact store and manager UI
  Settings/               settings
DylibStudioCore/          pure Swift package: everything that is not UI
  Project/                project model, templates, import/export
  Build/                  manifest, build script, pipeline state machine
  GitHub/                 workflow template, API client, models
  MachO/                  Mach-O parser and verifier
  Zip/                    ZIP reader + DEFLATE decoder
  Setup/                  resumable wizard state
  Tests/                  44 tests incl. the whole pipeline end to end
scripts/test-pipeline.sh  macOS test driver (core tests + app build + live e2e)
```

## Building

Requirements: Xcode 26.2 or newer (the project targets iOS 26 and uses the
Liquid Glass SwiftUI APIs), an Apple ID with a development team for device
runs.

```sh
open DylibStudio.xcodeproj
```

or headless:

```sh
xcodebuild -project DylibStudio.xcodeproj -scheme DylibStudio \
    -destination 'generic/platform=iOS' build
```

For a hosted build, connect this repository to Codemagic and start the
`ios-unsigned-ipa` workflow in `codemagic.yaml`. It runs on a hosted Mac and
publishes `DylibStudio-unsigned.ipa` as a build artifact. The IPA is unsigned;
installing it on a device requires signing with an Apple development
certificate and provisioning profile.

## Testing

The core package (models, pipeline, GitHub client, Mach-O parser, ZIP reader)
is plain Swift and runs anywhere:

```sh
cd DylibStudioCore && swift test
```

That suite includes `BuildPipelineEndToEndTests.testTheWholePipeline`, which
drives a project from creation through payload commit, dispatch, remote
compile/link markers, artifact retrieval and Mach-O verification against a
scripted GitHub that serves a real deflated artifact zip.

On a Mac, `scripts/test-pipeline.sh` runs the core tests and builds the app;
with `DYLIBSTUDIO_E2E=1` and a token it also runs a live build against a real
repository (see the script header).

## Setup and the GitHub backend

The first-launch wizard (resumable, recoverable, re-runnable from Settings)
prepares the local workspace and self-checks the Mach-O verifier, connects a
GitHub token (stored only in the Keychain), creates a private
`dylibstudio-builds` repository and writes the workflow file through the API,
then proves the toolchain with a probe build and a full test dylib build. The
user never installs dependencies and never touches YAML.

The workflow runs on a GitHub-hosted macOS runner (`macos-15` by default),
checks out the build branch and executes the generated `dylibstudio/build.sh`,
which selects the SDK with `xcrun`, compiles each source to an object file,
links with `-dynamiclib`, and produces `metadata.json` with the toolchain and
binary facts. Builds can be cancelled; the run history lives in GitHub Actions
and in the app.

## Design

SwiftUI with iOS 26 conventions: native toolbars and sheets (system Liquid
Glass), `GlassEffectContainer` + `.glassEffect(.regular.interactive())` on the
control layer, materials in the content layer, SF Mono for code, dark/light/
system appearance.
