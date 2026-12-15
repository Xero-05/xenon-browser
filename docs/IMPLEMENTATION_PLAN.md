# Xenon next update

Base version 0.1.14. Target one coordinated Windows update, [0.1.15](RELEASE-0.1.15.md). Keep each change independently testable and publish only after validating the actual distribution.

## Release priorities

| Priority | Work | Acceptance criteria |
| --- | --- | --- |
| Critical | Maintain the browser engine | Compare the lock with stable Windows x64 CEF regularly. Review Chromium release notes, verify downloads, refresh both source recipes and rebase the pinned patches. Build a complete matched distribution and audit its provenance. |
| Critical | Validate the release build | Run the shared live suites against the packaged DLLs, including functional improvements. For the Windows-decoder distribution, also test H.264/AAC, WebM, frame pacing and extension actions. Keep the exact binary hashes with the results. |
| High | Restore scoped collaboration and documentation | Route readiness waits through bound tabs, test modern and legacy discovery against the helper and both READMEs, and keep installation examples aligned with VERSION. |
| High | Simplify onboarding | Generate host configuration, diagnose connection and grant setup, then add a native Connect an agent wizard with host choices, permission presets and a guided first task. Aim for a first successful task within two minutes. Keep native approval and read-only defaults. |
| High | Make agent work visible | Surface help, held pauses, review requests and connected tabs together with workspace and worker names. Offer navigation and native controls, then add a live panel with a bounded summary of recent actions. Never include typed values. |
| High | Increase task reliability | Benchmark compact and full observations, deltas, post-action reads and semantic waits. Add nested scrolling, virtualized list and delayed chooser cases. Track verified outcomes, calls, bytes, duration and recovery counts. |
| High | Measure parallel performance | Measure latency, queue time, throughput and memory at 1/5, 4/20, 8/40 and 16/63 workers/agent tabs. The startup tab consumes the last of 64 slots. Compare an empty and full 4,096-entry journal, then run an eight-hour soak. Establish budgets from measured results. |
| High | Improve maintainability | Extract cohesive modules around attention, observation, input, chooser lifecycle and journal storage as each changes. Preserve handoff, interruption and recovery behavior with tests at each interface. Only change storage after profiling. |

## Implementation progress

- [x] Compare stable CEF with the lock in a separate weekly workflow and support both XZ and bzip2 bootstrap archives. Verify CMake and ATL discovery on machines with multiple Visual Studio installations.
- [x] Add a shared [live test runner](../tests/live-suites.ps1) for development and package validation, including the functional suite in Windows CI.
- [x] Expose scoped readiness waits and direct file lookup. Check both README tool lists, version links and SDK routing in the adapter suite.
- [x] Generate JSON and TOML host entries and add a read-only connection check. See [setup](GETTING_STARTED.md#4-configure-the-host).
- [x] Add a bilingual [Agent activity menu](USER_GUIDE.md#find-agent-tabs) that jumps to a selected tab without changing ownership.
- [x] Add payload measurement and a [parallel input benchmark](TESTING.md#parallel-input-benchmark) for empty and prefilled journals.
- [x] Update the stock engine and both source recipes to CEF 158.0.7, rebase the patches and verify the stock archive and license.
- [x] Deliver the native setup wizard, live activity panel, nested virtual list and delayed chooser fixtures. Measure memory in the parallel benchmark and support timed soaks.
- [x] Profile snapshot creation, serialization and disk flushes separately. Extract journal storage and verify durable dispatch, uncertain outcomes, migration and bounded retention.
- [x] Finish the matched Windows-decoder build and provenance audit. Recheck media, extension actions and release packaging with that build.
- [x] Measure the empty and full journal at 5, 20, 40 and 63 tabs with page-state verification and memory samples.
- [x] Resolve the socket listener warnings and repeat the 63-tab workload.
- [x] Run an eight-hour stock-engine soak alongside engine compilation. Track browser and renderer memory separately.
- [ ] Investigate remaining renderer memory growth. Establish budgets from repeated idle-machine measurements and measure first-task time with a new user.

## Baseline on December 14, 2026 (0.1.14)

The Windows build, 29 native tests, adapter typecheck and 220 adapter tests passed. All 15 live suite invocations passed on the existing Windows-decoder engine. The functional fixture measured 3,879 bytes for a compact observation and 14,529 bytes for a full observation of the same page. These measurements describe the existing modes. Physical menu interaction, the updated engine and packaged release still need separate validation.

| Workers / agent tabs | Initial journal size | Verified clicks | Median queue (ms) | p95 queue (ms) | Clicks per second |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 / 5, first run | 0 | 25 | 8.03 | 24.16 | 10.93 |
| 1 / 5, first run | 4,096 | 25 | 272.93 | 2,740.48 | 3.55 |
| 1 / 5, repeat | 4,096 | 25 | 285.47 | 2,707.16 | 2.76 |
| 1 / 5, repeat | 0 | 25 | 9.52 | 14.98 | 11.87 |
| 4 / 20, repeat | 0 | 100 | 20.82 | 262.87 | 21.82 |

Five rounds on synthetic loopback pages, with the five-tab trials repeated in reverse order. The full journal consistently slowed input on this machine. The samples are too small to set a performance budget. The first 20-tab run verified 100 clicks but failed cleanup. No matching browser process remained. The repeat verified browser exit, private pipe shutdown and persisted journal size.

SHA-256 of the tested binaries

- `Xenon.dll` — `05032b1a4841ade106f5256ff196ead688ba4ffd9b43ff49cb1344632ed3a042`
- `libcef.dll` — `c997b65a258453e2351a7ce9d6e3745c74c0c83861b68fe3217c7b6ad57a3554`

## Candidate validation on December 14, 2026 (0.1.15)

The December 14 [CEF index](https://cef-builds.spotifycdn.com/index.html) listed 158.0.7 with Chromium 158.0.8127.108 as the newest stable Windows x64 distribution. [Chrome stable releases](https://chromereleases.googleblog.com/search/label/Stable%20updates) had already reached 159. Check for a newer CEF build before publication. Both source recipes and the stock pin target the same CEF revision.

The stock Windows build passed all 29 native tests, adapter typechecking, 220 adapter and script tests and five branding checks. A synthetic Win32 driver tested setup and activity navigation, including read-only approval and unchanged ownership. The functional fixture verified 18 cases. The driver initially failed to identify Windows controls and one subsequent attempt timed out. The corrected run passed. Physical input and mixed DPI remain unverified.

The full journal used to recreate and serialize the complete grant and operation snapshot for each save. A 4,096-row probe measured about 12 ms to create the snapshot and 9 ms to serialize it, with additional variable disk flush time. Coalescing JSON saves alone still measured 1.83 verified clicks per second under load. The new serial writer commits changed metadata in SQLite with full synchronization before dispatch. Grants remain in the atomic JSON file. Back up the entire closed profile before migration, as earlier versions cannot load the new format.

All 12 applicable live suites have passing results for the same stock application, engine and adapter. Six passed in the package-bound run and six passed on targeted reruns. The original run exposed a transient message race in the wait fixture, two tab initialization failures, a pointer-down timeout, an outdated upload assertion count and a process cleanup error. The wait fixture now releases the page response after observing the loading state. The upload test expects 28 checks. After a cleanup error the persistence test verifies process exit, absence of remaining fixture processes and pipe shutdown. These are synthetic desktop tests.

Five rounds per workload, using a fresh Windows temporary profile for each run. The five-tab pair overlapped with engine compilation. The 20-tab pair ran after compilation stopped. Timing includes the verified post-click observation and excludes setup and shutdown.

| Workers / tabs | Initial records | Verified clicks | Queue median / p95 (ms) | Clicks per second | Final private memory (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 / 5 | 0 | 25 | 3.20 / 133.14 | 9.28 | 372 |
| 1 / 5 | 4,096 | 25 | 3.47 / 56.19 | 7.05 | 420 |
| 4 / 20 | 0 | 100 | 7.45 / 66.78 | 33.21 | 808 |
| 4 / 20 | 4,096 | 100 | 8.69 / 71.37 | 32.40 | 798 |
| 8 / 40 | 0 | 200 | 12.72 / 22.24 | 48.33 | 1,297 |
| 8 / 40 | 4,096 | 200 | 12.64 / 22.46 | 46.32 | 1,272 |
| 16 / 63 | 0 | 315 | 11.27 / 23.64 | 40.45 | 1,861 |
| 16 / 63 | 4,096 | 315 | 10.32 / 24.67 | 41.37 | 1,850 |

A full-journal five-tab run on the original workspace drive measured 10.33 verified clicks per second and 3.74 ms median queue time. The process-tree stop returned an error, but process exit, pipe shutdown and 4,096 retained records were verified. Other workspace trials had cleanup or request timeouts during source synchronization. The initial 40-tab run timed out at readiness. Both 63-tab runs emitted Node socket drain listener warnings during simultaneous requests. All 1,280 clicks in the table were verified in the page, and all eight runs confirmed normal exit, private pipe closure and the expected persisted row count. These short trials cannot establish long-term memory stability or an idle-machine performance budget.

The stock ZIP passed checksum verification and all 1,372 file checks. All six smoke checks passed when extracted to Windows temporary storage. On the workspace drive the first two attempts timed out and a third confirmed exit 0x80000003 during Chromium sandbox initialization. A direct copy of the build also reproduced this, with byte-identical runtime files. Delaying GDI+ and Windows shell initialization did not resolve it, so both experiments were reverted. The original build location worked. The cause of the location-dependent failure remains open. Keep the sandbox enabled.

The restored build passed five branding checks and 18 functional checks. With compilation idle, a repeat of the five-tab benchmark on the original drive verified 25 clicks each at **9.92 clicks per second with 4,096 entries** and 10.72 with an empty journal. Median queue time was 1.83 ms full and 18.92 ms empty. The p95 values were 34.41 and 51.96 ms respectively. Both browsers closed normally with the expected stored counts. The [sanitized validation record](test-results/0.1.15-stock-validation.json) distinguishes this rebuilt DLL from the earlier ZIP.

The stock engine lacks the Windows-decoder and extension patches. The separate custom source checkout completed dependency synchronization, patching and project generation. Compilation was paused to reduce desktop contention. The dedicated work directory supports an incremental resume with the same recipe and `-BuildOnly`. The installer fixture was stopped after the first destination check because Windows repeatedly prompted about unsigned executables. Installation, update and signing checks are still outstanding.

SHA-256 of the stock candidate

- `Xenon.dll` — `0b2c72b7b0402ac1ad9b608dbcb44bbbe823c9755245223641033dc0392604f3`
- `libcef.dll` — `75d159c9ed66a0425742e417a9dbda917dc521f9a4275c51c6a9b1690cd23184`
- ZIP — `c69ed6ba68a4be0bfdfc3f6a7c15749991c0a02d1bf06168fa9578f6fc04f25f`

## Startup and concurrency follow-up

A standalone probe reproduced Windows error 5 when creating a window station from the affected location. The browser now checks that access before initializing the profile. The restricted copy returned exit 1459 with a diagnostic and left the synthetic settings unchanged. The same build started normally from the original local folder. Windows still controls where the sandbox can start.

The benchmark used to register multiple drain listeners while its pipe was full. It now waits for each write to drain while keeping requests concurrent. A regression test withholds all 63 responses until every request arrives. With 16 workers, 63 tabs and 4,096 initial records, the repeat verified 315 clicks at 32.26 per second with no listener warning. Median and p95 queue times were 8.77 and 23.83 ms. The browser exited normally with the pipe closed and 4,096 records retained. Engine compilation was active during the measurement.

These checks used stock `Xenon.dll` SHA-256 `e36cc8368cbe31ee23f40f340ba1ab6237ba3dad72a613e57bb6c0f12c0c2d98` with the same stock `libcef.dll` as above. They do not establish media build acceptance.

A synthetic version 2 profile retained pairing, workspace restrictions, exact account scope and the worker cap across migration and restart. The unfinished operation remained uncertain without being replayed. The focused broker and updater tests both passed.

The native updater found no newer eligible release for 0.1.15. Starting from a simulated 0.1.13, it downloaded and verified the published 0.1.14 installer (206,631,063 bytes) in disposable storage without launching setup. Discovery of 0.1.15 itself requires publication.

The first hosted Windows build passed all 29 native tests but exposed a stale packaging requirement. CEF 158 supplies `dxcompiler.dll` without `dxil.dll`. An older local build had left `dxil.dll` in the output, so the earlier stock ZIP above must be discarded for release purposes. The revised package excludes it and verification rejects that stale archive.

After the packaging correction, the hosted build passed archive verification, isolated installation, upgrade, profile preservation, uninstall, the offline updater check and extracted-package smoke tests. The functional suite counted two pointer entries on its hover target over the lifetime of the page. Its batch check now verifies the filled value at Enter, exactly one subsequent hover and a single submission in that order. The other 11 stock suites passed on that run.

All 12 stock suites passed on the [corrected Windows run](https://github.com/Xero-05/xenon-browser/actions/runs/49432929499), including the ordered batch test. Linux passed as well. The run predates the renderer cleanup below.

The 20-tab, 4-worker soak with a full journal was stopped after about 80 minutes to investigate memory growth. At the last five-minute sample it had verified 169,560 clicks. Renderer private memory rose from 757 to 822 MiB in a separate 30-minute comparison, while the main browser stayed near 200 MiB. Click target resolution was retaining DevTools object handles across actions. The follow-up gives each action a separate group and releases it in every affected target session after its callbacks drain. The revised benchmark tracks renderer and browser memory separately.

The [repeat stock soak](test-results/0.1.15-stock-soak.json) verified all 998,820 clicks in eight hours (34.68 per second). Median queue time was 7.32 ms and p95 was 12.09 ms. The browser exited normally, the control pipe closed and 4,096 operations remained. Total private memory at 75 minutes dropped from 1,185 to 1,091 MiB across the two runs. Memory continued to grow in the repeat, from 1,245 MiB at four hours to 1,499 MiB at eight hours. Renderers accounted for 239 MiB of that increase. Both runs overlapped engine compilation. The workload passed its functional checks. Long-term memory stability is still open.

The [Windows and Linux run with renderer cleanup](https://github.com/Xero-05/xenon-browser/actions/runs/49440804559) passed 30 native test groups, 12 stock live suites, the isolated installer lifecycle and the candidate update check. This run preceded the custom engine patch correction. The first custom compile stopped at the extension tab query because Chromium 158 no longer qualified its permission-scrubbing helper with `tabs_internal`. The corrected patch calls the same helper as the surrounding Chromium query.

## Windows media build on December 15, 2026

The next compile reached extension activation and failed on the new reference-counted event argument type. The revised patch uses Chromium's event arguments while keeping the original profile restriction. Both recipes passed their audit, migration and release script tests. The complete media distribution passed source, codec and binary provenance checks. All 30 native test groups, the build script's adapter and browser-script tests and five branding checks passed. The stable Windows x64 CEF index still matched the pin.

Windows refused sandbox startup in the first test-only extension directory. Redirecting errors exposed the diagnostic after the initial timeout. The matching local copy initially lacked foreground focus, and Windows PowerShell rejected the unsigned foreground script. Using the project's popup window driver with PowerShell 7, the final isolated run passed all 33 checks. The synthetic manager, drawer and side-panel captures showed rendered content. The test used generated extensions and signed-out navigation. It did not approve a Store install or exercise physical input.

- Production `Xenon.dll` SHA-256 `0ca421209d8a5324c967d8052d8c6567b512d41a7450f9bc6316bb45c827d5f1`
- Test-only `XenonAuthTest.dll` SHA-256 `c7836d43681b4500768bd41ac3f0745b13a755719e45127fe0bd058b7e6a730a`
- Shared `libcef.dll` SHA-256 `53e947944bcc1cde367cafbff07cf601e1d708d23c6332bd78c28265d2928483`

The [media validation record](test-results/0.1.15-media-validation.json) binds the local unsigned installer and ZIP to this build. The ZIP passed all 1,374 file checks and six smoke checks in a local directory. At the restricted location the extracted browser reported access denied, returned 1459 and left the test profile unchanged. All 15 live suites passed on the matching production binaries, including H.264/AAC, WebM and foreground/background frame pacing. The native updater selected the actual local installer from simulated release metadata for a 0.1.14 client and verified its checksum without launching setup.

The initial hosted installer tests used a synthetic payload. The first local media package above has been superseded. Keep local media artifacts separate from the stock CI artifacts.

## Accessibility event retention and installed upgrades on December 15, 2026

The last half of the original eight-hour run showed about 483 additional private renderer bytes per verified click across 47 samples. A separate native allocation trace found a growing `ui::AXEvent` vector in Chromium's `AXObjectCacheImpl::AddEventToSerializationQueue`. Xenon kept a DevTools accessibility context open even between reads. Without a platform accessibility client, Chromium queued events for serialization without draining them. Xenon now releases its own inspector context on the same frame session after every full or partial tree reply. It still checks DOM backend identity, rendered evidence and actionability.

The [paired measurements and revised media candidate](test-results/0.1.15-memory-validation.json) cover the fix in `399c4a3`. On a synthetic page that generates 2,048 extra button clicks per verified action, the same 242-action sample used 119.2 MiB of renderer private memory before the change and 62.3 MiB after. Both two-minute production runs verified every counter update and retained 4,096 operations. The separate instrumented trace no longer showed the growing event vector. Its forced garbage collection was diagnostic only. The eight-hour run has not been repeated on this build.

The five-minute media comparison used four workers, 20 tabs, normal input and a full journal. It verified 11,420 actions at 38.02 clicks per second, with a 9.97 ms p95 queue time and a clean exit. Renderer private memory rose from 634.1 to 651.9 MiB across the final six samples. At five minutes the original stock run had reached 646.2 MiB and was still warming up. Engine, build load and sampling interval differed. This short run does not establish sustained memory stability.

The local media ZIP passed 1,375 file checks, six extracted-package smoke checks and all 15 live suites on matching binaries. The 0.1.14 updater accepted the revised installer in the offline candidate check. The ZIP predates this results entry.

The [first full hosted upgrade](https://github.com/Xero-05/xenon-browser/actions/runs/49569507775) retained synthetic settings but left two obsolete files in the stock installation. Setup now checks the published 0.1.14 file hashes and skips files supplied by the incoming package, modified files and links. The hosted check now fails if an old manifest entry remains outside the incoming payload.

The [repeat upgrade on a fresh Windows runner](https://github.com/Xero-05/xenon-browser/actions/runs/49573370214) passed. The runner installed the pinned public 0.1.14 package and upgraded it in place with the stock 0.1.15 CI installer. Both versions passed file, registration, startup and normal-exit checks. Synthetic settings and a profile marker survived, and neither obsolete file remained. This covers installer behavior with the stock build. The exact local media installer has not been installed over an earlier version. Physical UI and mixed-DPI checks remain separate.

## Release checklist

- [x] Review engine freshness and record the selected engine, recipe and outstanding update gaps. Follow [BUILD](BUILD.md#cef-security-maintenance).
- [x] Run native tests, adapter typecheck and tests, bootstrap checks, branding checks and the Windows workflow. Retain failures alongside reruns.
- [x] Verify normal startup in a local folder and a controlled refusal without profile changes at the restricted location on the final distribution.
- [x] Verify the runtime archive, extracted-package smoke test, binary-bound live suites, isolated installer lifecycle and pre-publication updater checks. Follow [TESTING](TESTING.md).
- [ ] After publication, verify the public asset digest and native discovery of 0.1.15 from 0.1.14. Do not install over a personal profile for testing.
- [x] Exercise pairing, interruption, ownership transfer and review with synthetic data on Windows. Record physical input and mixed-DPI coverage separately from fixture results.
- [x] Review [signing preparation](SIGNING.md). The current pipeline remains unsigned. Publisher verification, timestamping, installer naming and updater compatibility must be coordinated before switching channels.
- [x] Update version metadata, both READMEs, guides, release notes and sanitized validation records together.

## Follow-up candidates

Command palette, global tab search, split-screen supervision, workspace templates, resource monitoring, session snapshots and optional sleeping tabs. Evaluate sleeping tabs against ongoing agent work, media and live handoff guarantees first.
