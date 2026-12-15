# Xenon Browser 0.1.15

The [Windows x64 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.15) uses Windows decoders for H.264 and AAC playback. Both downloads are unsigned. Windows may display an unknown publisher warning.

## Working with agents

- In **Xenon Controls → Connect an agent**, choose the host format, run the displayed PowerShell command and approve the matching request. Xenon creates a separate workspace. Read-only access is selected initially. The optional interaction preset adds navigation and input. Neither preset shares other workspaces, files or saved accounts.
- In **Menu → Agent activity**, jump to a tab or open the live panel. The panel refreshes automatically and shows the most recent 20 operation outcomes in this browser session. A completed action does not establish that a website accepted it.
- The adapter can print JSON or TOML host entries and check an existing pairing. The scoped tab helper now supports readiness waits and relative file paths.

## Recovery and performance

Repeated clicks now release temporary element references in each affected frame session once the last action callback finishes. Xenon also releases its accessibility inspector after each tree read so Chromium stops accumulating events between observations.

The browser records changed operation metadata in SQLite with durable commits before dispatch. It retains the newest 4,096 records in admission order, with active records protected from eviction. It still treats unresolved actions as uncertain after restart.

**Profile compatibility.** On first launch, version 1 and 2 broker files migrate to version 3. Older Xenon releases cannot read version 3. Before upgrading, close Xenon and back up the complete profile if you might need to return to an older release. Keep the settings file, operation database and SQLite sidecars together. Never restore a single older file over a running profile.

If Windows denies the window station needed for sandboxed startup, Xenon now explains how to retry from a local installation and exits before initializing the profile.

## Engine and validation

The source and stock engine pins target CEF 158.0.7 and Chromium 158.0.8127.108. The stock runtime lacks the custom Windows decoder and extension patches. The [stock endurance test](test-results/0.1.15-stock-soak.json) verified nearly one million clicks over eight hours and exposed renderer memory growth. The [Windows media build](test-results/0.1.15-memory-validation.json) passed packaged browser and playback checks and reduced memory use in a short, event-heavy comparison. The full eight-hour test predates this fix. The unsigned installer passed offline updater verification. See [build instructions](BUILD.md) and [test selection](TESTING.md).
