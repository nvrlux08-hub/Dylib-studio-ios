# AGENTS — engineering rules for Dylib Studio

These rules bind every future change to this repository.

## Product rules

1. Dylib Studio is exclusively an iOS dylib development IDE. It is not Termux,
   not an Android app, not a general Linux terminal, not a Linux desktop
   environment, and not a general mobile OS. Users never interact with a Linux
   terminal; the app has no user-facing terminal at all.
2. Kernarium and Linux are internal infrastructure only. Reuse useful
   components where technically appropriate; never expose them as user-facing
   features. Kernarium is GPL-2.0 — adapt *patterns*, do not copy its code
   into this tree without a license decision.
3. Apple Xcode and the proprietary iOS SDK cannot be installed on iPhone.
   Actual Apple SDK compilation happens on a remote macOS GitHub Actions
   runner with Xcode installed.
4. Never label a non-Mach-O binary (e.g. an ELF `.so`) as an iOS `.dylib`.
   Every output is verified on-device by `MachOParser.verifyIOSDylib` before
   it is presented or saved.
5. Write actual implementations. No mock buttons, no simulated build progress.
   Every stage shown in the UI corresponds to work that really happened.

## Engineering rules

1. Audit first, implement incrementally. Keep the project buildable in Xcode
   at every step; deliver a working app, not a UI prototype.
2. `DylibStudioCore` stays UI-free (no UIKit, no SwiftUI) and is validated by
   `swift test` on any platform. Extend its tests whenever behavior changes.
   The end-to-end test (`BuildPipelineEndToEndTests.testTheWholePipeline`)
   must keep passing.
3. The iOS target uses SwiftUI with native controls only. No WebView as UI.
4. Secrets: the GitHub token lives in the Keychain (`KeychainStore`) and is
   sent only to `https://api.github.com` over TLS. It must never be written to
   UserDefaults, logs, artifacts or this repository. User-supplied flags and
   names that reach the runner script are validated against a shell-safe
   character allowlist in `BuildPipeline`.
5. The workflow file is generated (`WorkflowTemplate`) and provisioned through
   the API. Users never create or edit YAML. Keep the workflow generic: it
   runs `dylibstudio/build.sh` from the dispatched branch and uploads `out/`.
6. Keep the artifact pipeline honest: artifact zips are unpacked with the
   in-tree ZIP/DEFLATE reader, CRC-verified, size-checked and Mach-O-verified
   before an `ArtifactReceipt` exists.
7. When touching the remote build, re-run `scripts/test-pipeline.sh` on macOS
   and, for real end-to-end validation, its `DYLIBSTUDIO_E2E=1` mode against a
   throwaway repository.

## Layout

- `DylibStudio/` — the SwiftUI application (sync-group folder; adding files
  needs no project edit).
- `DylibStudioCore/` — the pure Swift package; `Tests/DylibStudioCoreTests`
  covers models, scripts, GitHub client, Mach-O, ZIP and the whole pipeline.
- Do not add dependencies without discussion; the tree is dependency-free on
  purpose (Foundation, Security, UIKit, SwiftUI only).
