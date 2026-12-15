# Release notes

## 0.1.15

Read the [profile migration notes](RELEASE-0.1.15.md#recovery-and-performance) before upgrading to the [Windows x64 media release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.15).

- Save changed operation records in SQLite, sharing durable commits across concurrent tabs. Version 3 pairs the settings file with its operation journal.
- Use **Connect an agent** to grant read-only or interactive access to a new workspace. **Open live activity** shows up to 20 recent operations.
- Use CEF 158.0.7 with Chromium 158.0.8127.108 and Windows decoders for H.264 and AAC playback.
- Release temporary element references and accessibility inspector contexts after use to reduce memory growth during repeated actions.
- Open **Menu → Agent activity** to find help requests, reviews, paused tabs and other agent tabs across windows. Selecting a row opens the tab with its ownership intact.
- Print JSON or TOML host configuration during pairing, or run `check --config` to verify an existing connection and review access.
- The scoped helper supports `tab.waitReady()` and typed `relativePath` file lookup.

## 0.1.14

See the [0.1.14 notes](RELEASE-0.1.14.md) for the changes, engine details and release limits.

**Real-page `compact: true` observation pruning and compact delta computation (PR #72).** Tightened `compact: true` observations to omit empty-name non-interactive structural/formatting/decorative nodes, text-covered pure structural wrappers, duplicate `StaticText` inside enclosing verified interactive controls or headings, and `bounds` (plus redundant provenance) on non-interactive verified nodes while preserving interactive controls, custom `StaticText` upload triggers, uncertain candidates and security/coverage metadata. Computed `sinceObservationId` deltas directly on compacted nodes when `compact: true`.

**Transient upload popover activation and iframe-shift revalidation (PR #72).** Removed the intermediate hover sweep before direct upload entry clicks so transient hover/mouseout-sensitive popovers stay open, added `DOM.getBoxModel`/`translate()` parent-frame shift pre-press revalidation (`stale_geometry`), allowed `pointer-events: none` text passthrough and upload-only transparent same-document `<input type="file">` overlays, recognized semantic `menuitem`/`option` upload entries, and added allowlisted `error.reason` codes on `not_actionable` and `upload_activation_failed`.

**Hybrid native file-chooser interception for agent clicks, keys and batches (PR #72).** Added `CefDialogHandler::OnFileDialog` interception for agent-dispatched `click` (element or screenshot coordinate), `Enter`/`Space` `key` and `xenon_batch` file choosers without displaying a Windows OS modal dialog. Supported choosers return an opaque `chooserId` and strictly sanitized `acceptFilters` for fulfillment or cancellation via `xenon_upload(chooserId, fileId | cancel: true)`, unsupported directory/save or unauthorized choosers cancel immediately without showing an OS modal, `xenon_batch` stops remaining steps on a pending chooser, and pending choosers auto-cancel on navigation, human activity, protected auth, handoff/disconnect/revocation, 60-second TTL or any other mutating tab command.

## 0.1.13

See the [0.1.13 notes](RELEASE-0.1.13.md) for the changes, engine details and release limits.

**Scrolled textarea visibility and screenshot-grounded `type` action (PR #69).** Fixed `inset_clip("none")` pruning scrolled uncertain controls on `html, body { height: 100% }` pages, preserved independently verified `<label>` names on uncertain inputs, allowed viewport-straddling multi-line `<textarea>` elements to verify an unoccluded visible patch (`unoccluded_visible_patch`), and stopped transparent border-only / outward-outline overlays from causing false `boundedPaintOcclusion`. Added screenshot-grounded `xenon_interact` `action: "type"` (excluded from `xenon_batch`) that validates `document.activeElement` in an isolated world and refuses password, OTP, `-webkit-text-security`, disabled, read-only, inert, embedded-frame, hidden, off-viewport or occluded targets before inserting text.

**Agent efficiency, evidence export and multi-worker reliability (PR #70).** Added `--evidence-root <dir>` CLI flag lazily creating a per-session private (`0700`) subdirectory and returning `evidenceExport.directory` and exact saved `files` on exported replies. Added `createdTabs` (`[{ tabId, ownershipGeneration, controlGroupId }]`) on `click` and `xenon_batch` replies when clicks spawn owned tabs/popups in the same control group, optional text-only `observeAfter` on `xenon_interact` and `xenon_batch`, `scroll` steps (`direction`, optional `amount`) inside `xenon_batch`, and `sinceObservationId` delta responses on `xenon_inspect`. Tightened `compact: true` payloads (hoisting repeated per-node defaults into `nodeDefaults`, condensing static `visibility.limitations` and clean `textSafety.limitation` to machine-readable codes, rounding CSS pixel bounds, and deduplicating redundant container text). Added a single bounded 200 ms settle retry for transient `privacy_guard_initializing` and same-document `inspection_changed` during `xenon_observe`/`xenon_inspect`, and scoped mutation `operationId` deduplication and `xenon_operation` lookup per `(clientId, agentSessionId)` to prevent cross-worker collisions.

## 0.1.12

See the [0.1.12 notes](RELEASE-0.1.12.md) for the changes, engine details and release limits.

**Compact, filtered and delta observations plus enhanced `xenon_wait`.** `xenon_observe` and `xenon_inspect` add `compact: true` (`nodeDefaults`), native `roles` and `interactiveOnly` filters, deduplicated `visibility.limitations`, and `sinceObservationId` delta responses. `xenon_wait` is now case-insensitive without 300-node truncation and adds `anyOf`, `absent: true` and `returnMode` (`full`/`matching`/`none`).

**Human-agent handback UX and push activity.** `xenon_attention` distinguishes `kind: "help"` (orange pulse + floating **Done — resume agent** / **Hold while I work** banner) from `kind: "review"` (steady teal indicator + **Mark reviewed**), backed by a toolbar **Attention Queue** button. The local pipe now pushes client-scoped `control.activity` updates immediately, paired with a zero-polling `xenon_wait_ready` tool.

**Batching, stale diagnostics and cropped screenshots.** `xenon_batch` adds `hover` and safe `key` steps, `stale_element` reports an allowlisted `staleReason`, and `xenon_screenshot` supports `clip` and `candidateId` crops gated behind the unchanged full-page multi-frame credential scan.

## 0.1.11

See the [0.1.11 notes](RELEASE-0.1.11.md) for the fix and release limits.

**Lower-page references on pages with propagated overflow.** Pages that put overflow on the root or `body` no longer lose every verified reference below the first screen after scrolling. Only the viewport-defining element's own box clip is skipped, as in Chromium; other clips, occlusion and text checks are unchanged.

## 0.1.10

See the [0.1.10 notes](RELEASE-0.1.10.md) for the fixes and release limits.

**Screenshot-visible upload entries.** Rendered text omitted from Chromium's accessibility tree can now receive a verified reference. Uploads still require an approved opaque file handle and revalidate the current text, frame, document and pointer target before opening its chooser. This fixes the reproduced synthetic failure; the original Oracle application cause remains unconfirmed.

**Reload confirmations and dropdown placement.** Pages warning about unsaved changes now show their reload/navigation confirmation in Controls instead of silently leaving reload waiting. Accept continues the pending action; Dismiss keeps the page. Long page dropdowns are shifted into their source monitor's usable screen area and limited to that area when oversized.

## 0.1.9

See the [0.1.9 notes](RELEASE-0.1.9.md) for the viewport and input fixes, sidebar polish, engine versions and release limits.

**Viewport and input fixes.** Minimized windows retain usable tab dimensions. The adapter rejects incomplete fill/select/check actions, empty selections and malformed keys before dispatch. Background dropdown keyboard selection and screenshot-bound foreground input have regression coverage.

**Agents can leave finished work marked for you.** `xenon_attention` accepts `persist: true`. A tab marked that way keeps its orange mark after the agent finishes, disconnects or releases it, until you dismiss it, close it, take it or another agent takes it. Only the tabs an agent marks light up.

**Keep agent tabs open per workspace.** A new **Agents can close tabs in this workspace** setting in Controls lets you stop agents closing tabs where they prepare work for you. Agents get `TAB_CLOSE_DISABLED` and can read the setting from `xenon_workspaces`. New workspaces you create start with it off; automatic agent workspaces and existing workspaces keep allowing closes.

**Zod 4.6.7.** The validation dependency is patched for [GHSA-mrhx-c7xc-m3w5](https://github.com/advisories/GHSA-mrhx-c7xc-m3w5), which can exhaust memory while validating oversized collections.

**MCP SDK 2.3.1.** The adapter and test clients use MCP TypeScript SDK 2.3.1, which fixes GHSA-jm63-cq47-j5jp, GHSA-46jr-4wx8-v453, GHSA-rvq5-wwqv-78pq and GHSA-6prh-2h8m-c8cw. Those advisories cover the SDK's HTTP transports, bearer authentication and HTTP clients; Xenon's adapter serves only stdio and was not exposed to them.

## 0.1.8

Includes all changes merged since 0.1.7. See the [0.1.8 notes](RELEASE-0.1.8.md) for downloads, engine details and validation limits.

The [0.1.8 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.8) publishes the unsigned installer, portable ZIP and both checksums as the latest regular release. The [publication record](test-results/release-0.1.8-publication.json) binds their verified digests to the release source and [validation](test-results/release-0.1.8-validation.json).

**Extension panel and extension surfaces.** The Extensions button opens a compact panel with icons, current-site access, a site switch, pin controls and individual menus for options, details, permissions and removal. Pinned extensions appear on the workspace's toolbar. Xenon's engine hosts genuine Chromium action popups, extension-requested `chrome.action.openPopup()` and docked side panels for ordinary Alloy tabs. Programmatic popups do not grant click permissions; `sidePanel.open()` retains its user-gesture check. Global and tab-specific panels support closing, options and opened/closed events. Stale pages and protected/private contexts refuse action dispatch. Broader Chrome window/tab APIs remain limited.

**Store installation crash.** Chromium can create a temporary browser for its installation-completion UI. Xenon now keeps that hidden browser alive through the queued completion callback before closing it, preventing a crash after download while retaining native permission confirmation and package verification.

**Chromium extension manager and direct Store installation.** **Extensions → Manage extensions…** opens Chromium's actual manager for the current workspace, with extension cards, search, details, permission controls and Chromium's lifecycle. **Extensions → Chrome Web Store** opens the real Store and native install confirmation in that workspace's Extensions tab. These tabs are human-only and cannot enter MCP tab inventories. Existing copied extensions remain under **Legacy copied extensions…** with their original restart-based behavior and optional verified link importer. Xenon's ordinary pages still use Alloy hosts, so this does not establish full extension popup/tab-API compatibility. See the [user guide](USER_GUIDE.md#extensions) and [security boundary](SECURITY.md#extensions).

**Screenshot coordinates beside scrollbars.** A page screenshot includes its scrollbars, but its `scaleX`/`scaleY` treated the whole image as page content, so coordinates computed from the image drifted by up to the scrollbar width toward the right and bottom edges. The scale is now image pixels per CSS pixel at any display scale or browser zoom, and points over a scrollbar are rejected. See [MCP](MCP.md#tools).

**Screenshot coordinates while pinch-zoomed.** A person can pinch-zoom a page with a touchscreen or precision touchpad. Coordinate checks used the unzoomed page area, so a click or drag could reach page content outside the magnified view the screenshot showed, and a pinch after a screenshot left its coordinates current. Coordinates must now fall inside the screenshot's visible area, and a pinch or pan invalidates them. See [MCP](MCP.md#tools).

**Rendered evidence and element actions while pinch-zoomed.** Observations treated the whole unzoomed page area as rendered while a person had pinch-zoomed, so controls outside the magnified view were reported as visible with action references, and a click on one landed out of view. `xenon_inspect` also failed on every attempt while pinched. Observations now cover only the magnified view and report it as their `viewport`, element actions are rechecked against it, and agent pointer movement and scrolling stay inside it. See [MCP](MCP.md#tools).

**Agent pointer and inspector while pinch-zoomed.** While a person had pinch-zoomed a page, the on-screen agent pointer was drawn at the unzoomed position, and an agent movement after a person moved the mouse started from a point scaled by the pinch. The Elements inspector matched hover and page picking at the unzoomed position and drew its highlight there. Each now converts through the current pinch scale and pan. Agent input already stayed inside the magnified view; these were display and diagnostic errors. See [Developer mode](USER_GUIDE.md#developer-mode).

## 0.1.7

0.1.7 replaces the withdrawn 0.1.6 and includes all of its changes below. The [0.1.7 notes](RELEASE-0.1.7.md) also cover the engine and the release checks.

**Website video through Windows.** H.264 and AAC play alongside WebM. Windows decodes them: H.264 on your graphics hardware and AAC with Windows Media Foundation. Xenon contains no H.264 or AAC decoder of its own, unlike the withdrawn 0.1.6. H.264 needs GPU video decoding that Windows supports, with no software fallback, and Windows N editions need the Media Feature Pack for AAC. Protected streaming that needs Widevine still does not play.

**Smoother video beside busy tabs.** Animated background tabs no longer freeze the selected tab's video for about 0.4 seconds every few seconds. Covered tabs paint once per second unless an agent is working in them, with full rate restored before an agent's page operation runs and kept for 15 seconds after the last one. Their scripts, timers, network and audio are unaffected.

Packages use a CEF engine built from source at the same CEF and Chromium revisions, from the pinned `cef.mediaSourceBuild` recipe. Because hosted CI builds only the stock engine, 0.1.7 was built, packaged and tested on a maintainer machine before publication.

The [0.1.7 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.7) publishes both unsigned formats and their checksums as the latest regular release. The [publication record](test-results/release-0.1.7-publication.json) binds the uploaded digests to that local build and its test reports.

## 0.1.6

**Withdrawn; see the end of this section.**

The [0.1.6 notes](RELEASE-0.1.6.md) also cover address suggestions, the site-information button, the certificate warning's links, the agent cursor glow, website video and the release checks.

**Agents can ask for your help.** The new `xenon_attention` MCP tool lets an agent mark a tab it controls as needing you, for a CAPTCHA, MFA, a passkey or an approval. The tab's border pulses orange until you have been at it, and a background window's taskbar button flashes. **Settings → Agents** can also show a Windows notification, off by default, that opens the tab when selected. **Dismiss help request** withdraws a request.

**Full screen.** **F11** (or **Menu → Full screen**) hides Xenon's toolbar and sidebar. A website's own full-screen request, such as a video player's, now takes over the screen for a tab you control, with a notice naming the site; **Esc** or switching tabs ends it. Pages in agent-controlled tabs still fill only their tab area.

**Site icons** appear on tabs.

**Links for other apps.** `mailto:`, meeting-app and similar links now open their registered Windows app after a native prompt naming the site, the app and the link. Only the page you are looking at can ask, after your own input or in a tab you control; agent-caused requests are blocked. Schemes that run programs, files, searches or diagnostics are never offered, and links are escaped before Windows receives them.

**Screen sharing.** Video-call sites can share your screen after a **Website permission request** that explains Xenon shares every display, not a single window. Agents cannot start sharing, and their screenshots of a sharing tab fail with the new `screen_sharing` error. A red icon marks a sharing tab, and its menu can stop sharing by reloading the page.

**Default browser.** The installer registers Xenon with Windows for `http` and `https` links; **Settings** opens Windows' Default apps page for Xenon and shows whether it is the default. Links from Windows open in a new Personal tab, or start Xenon with the link; a second launch hands its link to the running browser.

**Bookmarks and history.** **Menu → Bookmarks** (**Ctrl+Shift+O**) is now a manager with folders, rename, move, delete and search. **History** can be searched and individual visits deleted. **Clear browsing data** (**Ctrl+Shift+Del**) clears a workspace's history and cookies for a time range, plus other site data and the cache; agents in that workspace pause.

**Import.** Bookmarks and history import from Chrome, Edge, Brave, Vivaldi or Chromium profiles, or from a bookmark HTML file exported by any browser. Passwords and cookies are never read; passwords still come in through CSV import.

**Settings** chooses the address box's search engine (Google, Bing, DuckDuckGo, Brave Search, Ecosia, Startpage or Baidu), theme and language.

**Website video.** H.264 and AAC now play alongside WebM. Release packages use a CEF engine built from source with Chromium's proprietary codecs, at the same CEF and Chromium revisions; protected streaming that needs Widevine still does not play. Because hosted CI builds only the stock engine, 0.1.6 was built, packaged and tested on a maintainer machine before publication.

See [user guide](USER_GUIDE.md), [security](SECURITY.md#native-browsing-features) and [testing](TESTING.md#browser-essentials-candidate).

0.1.6 was published on October 17 as the latest regular release and switched back to a draft the same day because codec licensing for distributing its built-in H.264 and AAC decoders had not been confirmed. Its four files, built and tested locally with the codec-enabled engine, and the `v0.1.6` tag are kept unchanged; v0.1.5 was the latest published release again until 0.1.7 replaced it. The [publication record](test-results/release-0.1.6-publication.json) binds the uploaded digests to that build and records the withdrawal.

## 0.1.5

The [0.1.5 notes](RELEASE-0.1.5.md) also cover the toolbar resize repaint fix and the release checks.

**Password groups.** Saved accounts are now **Default** or **Sensitive**. Tick **Allow all Default passwords** when configuring a client (inherited by workspaces that inherit client accounts) or a workspace, and that client can use every Default account at its exact HTTPS origin, including logins saved later, without granting each one. Sensitive accounts still need an individual grant. The Save bubble saves new logins as Default unless you tick **Sensitive**; **Save account** and **Import CSV** ask for the group too, and **Make sensitive**/**Make default** in Controls → Passwords moves an account. Moving an account to Sensitive withdraws group access immediately. Existing accounts start as Sensitive, so no account gains agent access until you choose. The autofill list's **Agents:** line now counts both kinds of access. Groups are native-only; MCP sees the same opaque handles plus a `defaultAccounts` flag in `clientPolicy`.

**Passkeys** go through Chromium's WebAuthn support and the Windows authenticator, and only the human can start them. Tabs the human controls are unchanged. In a tab an agent controls, a passkey request reaches Windows only right after the human's own click or key press in that tab, so no handoff is needed; a request an agent's action causes is refused with `NotAllowedError` before Windows is asked, and `xenon_control_status` reports `passkeyNeedsHuman` until the tab navigates. A ceremony the human starts pauses agent input until it ends, and passkey suggestions in sign-in fields are off in tabs the human does not control. Tabs Xenon opens now load their website only after this gate is installed, and cross-origin frames wait for it; a popup's first document is not covered. See [security](SECURITY.md).

The [0.1.5 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.5) publishes both unsigned formats and their checksums as the latest regular release. The four files are the artifacts of the merged release commit's Windows CI run; the [publication record](test-results/release-0.1.5-publication.json) binds the uploaded digests to that run and its test reports.

## 0.1.4

See the [0.1.4 notes](RELEASE-0.1.4.md) for the visibility-filter, uncertain-click collection, address-bar and selection-styling changes.

## 0.1.3

The [0.1.3 notes](RELEASE-0.1.3.md) describe its native developer tools. 0.1.3 also shipped the desktop shell, tab, saved-account, update and extension changes below.

**Desktop browser layout.** Each window now has a Chrome/Edge-style toolbar across the top: back, forward and reload, a rounded address box with a saved-password key and bookmark star, an ownership chip, and Extensions, Controls and ⋮ menu buttons. Vertical tabs sit below it in a compact sidebar with **New tab** at the top. Find floats over the page instead of resizing it. The menu is regrouped (Zoom, Appearance, Help submenus) and adds new window, reopen closed tab, passwords, extensions and workspace cleanup. Chromium shortcuts were added: **Ctrl+N**, **Ctrl+Shift+T/N/W**, **Ctrl+Tab**, **Ctrl+PgUp/PgDn**, **Ctrl+1–9**, **Alt+D**, **F6** and **Ctrl+R**; tab-switching and focus shortcuts do not pause agents. Page link context menus offer opening in a new tab or window and copying the link.

**Tabs and windows.** Xenon can open several windows. Drag a tab to reorder it, drop it in another window, or drag it out to start a new one; this keeps the live page, owner and pause unchanged. Dropping a tab on another workspace reopens its address there after confirmation, because a live page cannot change profiles; the broker refuses this while an agent owns the tab's control group, a handoff is pending or agent input is running, and for private and protected sign-in tabs. A right-click tab menu adds new tab below, duplicate, pin, mute, copy link, bookmark, move to window or workspace, take ownership and close others/below/all.

**Workspace cleanup.** **Close all tabs…** on a workspace heading, in the menu or in Controls closes every tab in that workspace after confirmation. Queued agent work is canceled and refused first, accepted input drains, and the workspace, its sign-ins, history, permissions, agent grants and saved passwords are kept. Agents see the new `TAB_CLOSING` error for tabs being closed.

**Saved accounts.** The human account picker is now a Chrome-style list directly under the focused login field: click an account, or use the arrow keys and **Enter**, to fill without submitting. Each account shows which agents have access through an opaque account handle, with **Manage passwords…** and **Agent access…** rows that open Controls. The toolbar key requests the list for the current page. The Save/Update offer is a bubble under the key. Filling and saving remain explicit native actions; vault plaintext still never reaches MCP.

**Saving and filling Google-style sign-in.** Xenon can now offer to save logins from sign-in pages that work through script rather than an HTML form submission, such as Google's two-step page. Pressing **Enter** or the sign-in button after typing a password creates a pending offer that appears only once the page moves on (navigates or removes the password box); a password box that stays put is treated as a failed attempt. When the password step does not repeat the account, Xenon uses the account typed on the previous step of the same site in that tab. Forms that cancel the browser's submission and send it from script are handled the same way. The saved-account list now appears each time you click an eligible login field, as in Chrome and Edge, rather than once per page.

**Updates.** Xenon now checks for a newer release about 20 seconds after start and every six hours, unless turned off in the Updates window. An available update puts a blue dot on the Controls button, adds **Update Xenon to …** at the top of the ⋮ menu and labels the Controls update button with the version. Checking never downloads or installs anything.

**Shell polish.** The page outline has rounded corners on all four sides. The tab sidebar's scrollbar is on its outer edge so it no longer separates the selected tab from the page, and a new tab scrolls into view. A workspace heading's **+** keeps its place with **…** appearing beside it on hover, and a quick second click on **+** opens another tab instead of collapsing the workspace; adding a tab to a collapsed workspace expands it. Title changes no longer rebuild the sidebar, which removes flicker and scroll jumps while pages load, and the toolbar no longer shifts (leaving a stale bookmark star) while a new tab opens.

**Extensions.** **Controls → Extensions** adds unpacked Manifest V3 Chromium extensions, which Xenon copies into its data directory and loads into persistent workspaces at the next start. Extensions can be turned off, removed, and their options or popup pages opened in a human tab. Chrome Web Store installation and extension toolbar popups are not supported. Extensions can read and change the sites they run on, including pages agents use; see [security](SECURITY.md#extensions).

The broker's cleanup and move rules, the extension store, the passive-shortcut policy, script-driven capture and the update preference have new tests. Physical UI checks, real Google sign-in and real extension loading have not yet been run on these changes; see [testing](TESTING.md#desktop-shell-tabs-credentials-and-extensions-candidate).

## 0.1.2

**Theme: Light** and **Theme: Dark** now apply to web content as well as the native shell. Pages receive the matching `prefers-color-scheme`, and about:blank and Chromium-drawn page UI such as context menus follow the saved theme; **System** continues to follow Windows. Chromium reads the choice once per process, so a theme changed while Xenon runs updates the shell immediately and applies to web pages after restart; the status line says so. No CDP, page script or DOM change is used for colors.

The native shell and Controls have keyboard focus rings, hover fades, a selected-tab highlight that glides between rows and crossfades between ownership colors, quieter inactive close buttons, an ownership dot beside the status text and a loading bar drawn in the shell strip above the page. The ⋯ menu now opens upward from the sidebar rail instead of extending outside the window. Animations follow the Windows **Animation effects** setting and are off in high contrast. Stale tab-list paint after widening the sidebar and hover flicker in Controls are fixed. All of this is shell paint: page windows are never moved, resized, focused or reconfigured by it, and ownership and handoff behavior are unchanged.

The MCP pipe now keeps accepting connections after a failed connect, for example a client that opens and immediately closes the pipe. Previously one such failure stopped the acceptor, and no adapter could connect until Xenon restarted. Each replacement listener is created before the failed one closes, so recovery does not release the pipe name; the owner-only ACL, remote-client rejection and 32-connection limit are unchanged. Pairing and evidence-export files are now protected by running `whoami.exe` and `icacls.exe` from their absolute System32 paths, so a same-named program in the current folder cannot skip the ACL step. `VERSION` is the single source for the native, CMake and reported MCP server versions.

Both Windows x64 formats remain unsigned: a per-user installer and a portable ZIP, each with a SHA-256 checksum. Dependency pins are unchanged; CEF `154.0.34+g14c5a08` (Chromium `154.0.8037.98`) was still the newest stable Windows x64 CEF build when checked on October 6. Close Xenon and reconnect the MCP adapter after upgrading. Existing profiles and pairing configuration remain separate from application files. Physical UI, high-contrast, non-100% DPI and real-site acceptance remain outside the validated scope; see [testing](TESTING.md).

The [0.1.2 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.2) publishes both unsigned formats and their checksums as the latest regular release. The four files come from the merged source's Windows CI run, which now also smoke-tests the extracted ZIP and runs seven live browser suites on the packaged DLL. All 1,299 runtime hashes passed. The same DLL passed local dark-mode, native-driver, AuthTest and Computer Use operator suites. Release testing found and fixed an unreleased tab/frame color mismatch during human pauses. [Validation](test-results/release-0.1.2-validation.json) and [publication evidence](test-results/release-0.1.2-publication.json) retain the binary binding, earlier failures, uploaded digests and native updater download verification.

## 0.1.1

0.1.1 promotes the browser functionality already published in alpha.19 to a regular GitHub release, marked latest. Native, MCP and package versions are aligned at 0.1.1. The complete matching CEF runtime is updated to `154.0.34+g14c5a08` (Chromium `154.0.8037.98`), matching Chrome's current Windows stable version checked October 5. Other dependency pins and Xenon's browser behavior are unchanged.

The release includes isolated workspaces and parallel MCP workers, native ownership and human-input pauses, guarded action batches, scoped file discovery, combined page inspection, private opt-in evidence export, saved-account workflows, and the English/Simplified Chinese native UI. Both Windows x64 formats remain unsigned: a per-user installer and a portable ZIP, each with a SHA-256 checksum. Close Xenon and reconnect the MCP adapter after upgrading. Existing profiles and pairing configuration remain separate from application files.

The regular release designation does not expand the documented validation scope. Physical UI and real-site acceptance gaps, unsigned publisher verification and credential-flow limitations remain documented in [testing](TESTING.md) and [security](SECURITY.md). Release checks and post-packaging/publication evidence are recorded separately for the rebuilt 0.1.1 binaries.

The [0.1.1 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.1) publishes both unsigned formats and their checksums as the latest regular release. All 1,295 runtime hashes, six extracted-package smoke checks and the merged source's Windows CI passed. [Validation](test-results/release-0.1.1-validation.json), [package evidence](test-results/release-0.1.1-package-smoke.json) and [publication evidence](test-results/release-0.1.1-publication.json) retain the final binary binding, earlier fixture failures, uploaded digests and native updater download verification.

## 0.1.0-alpha.19

Granted-file discovery supports filename/relative-path queries and opaque continuation cursors, with explicit truncation and incomplete-scan reporting. Native validation keeps every page bound to the original worker, workspace and grants. Malformed handles and authorized scope mismatches have clearer diagnostics; unknown or foreign handles retain conservative denials.

The new `xenon_inspect` read returns visible nodes, a permitted PNG and broker control metadata under one observation ID. Native checks validate the capture interval and withhold changed or protected evidence. Page scripts and canvas continue running. The official-MCP scoped worker/tab helper binds scope, keeps action evidence explicit and retains operation IDs when a connection fails without retrying mutations.

Hosts can opt into `serve --evidence-dir <new-private-directory>` to save exact public MCP tool requests and replies, operation IDs and permitted PNGs in a private bounded directory. Export starts on the first accepted tool call, including with modern SDK discovery. Native operation replies now include queue/execution timings, and batch results include per-step durations. Worker instructions are shorter while retaining ownership, privacy and stale-evidence requirements.

Both Windows x64 formats remain unsigned prerelease artifacts. Restart Xenon and reconnect the adapter after upgrading so the host discovers the new tool. Runtime dependency pins remain unchanged, including the documented Chrome security-update lag. See the [MCP reference](MCP.md), [agent guide](AGENT_GUIDE.md) and [validation scope](TESTING.md).

The [alpha.19 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.19) publishes the installer, portable ZIP and both checksums. All 1,293 extracted runtime hashes, six packaged-browser smoke checks and the merged source's Windows CI passed. [Package evidence](test-results/alpha19-package-smoke.json) and [publication evidence](test-results/alpha19-publication.json) bind the uploaded bytes and native updater download verification.

## 0.1.0-alpha.18

Agents can use `xenon_batch` to fill multiple visible fields, select options, check boxes and click observed controls in one MCP call. Up to 16 simple actions run in order using the original observation and one operation ID. The eight-action synthetic form sequence uses one interaction call instead of eight; harness timings exclude model inference and do not establish a general model-speed improvement.

The native broker validates the entire plan before input, then uses the existing guarded action path for every step. A failed or stale target, navigation, changed evidence, human activity, authentication protection or authority loss stops further actions. Handoff drains only the current finite gesture. Results distinguish completed, stopped and unknown outcomes, identify the unsuccessful step and mark untouched steps as skipped. Applied actions are not rolled back, refreshed, retargeted or automatically retried. New controls revealed by an action need a separate observation. Credentials and uploads retain their dedicated tools.

Both the Windows x64 installer and portable ZIP remain unsigned prerelease artifacts. Close Xenon and stop/reconnect the MCP adapter when upgrading so the host discovers the new tool. Existing profiles and pairing configuration remain separate from application files. Runtime dependency pins are unchanged, including the documented lag behind Chrome's newer security update. See [batch usage](MCP.md#batching-simple-actions) and the [validation scope](TESTING.md).

The [alpha.18 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.18) publishes both formats and their checksums. All 1,287 runtime hashes, four packaged-browser smoke checks and the release source's Windows CI passed. [Package evidence](test-results/alpha18-package-smoke.json) and [publication evidence](test-results/alpha18-publication.json) bind the uploaded bytes and native updater verification. Release downloads now retain only alpha.16–18; older source tags and history remain available.

## 0.1.0-alpha.17

The native saved-account picker can appear about 250 ms after physical input releases and leaves an eligible login field focused. It no longer waits for the full two-second agent cooldown; that pause still applies to agent input. Held input, dialogs, navigation, new activity and vault lock continue to block or invalidate offers.

Human-confirmed autofill now recognizes explicitly marked username/current-password inputs outside a form, including a Google-shaped `username webauthn` step with a hidden password decoy. A unique marked username takes precedence over unrelated text fields. Phone usernames and revealed passwords marked `current-password` are supported. Filling remains bound to the exact HTTPS origin and original fields, requires native account selection and never submits or grants agent account access.

Protected agent sign-in now submits with the single visible native login button when present, preserving its name/value for flows such as CWL's `_eventId_proceed`. Ambiguous submitters and unsafe form/button overrides are refused. Bound fields and destinations are rechecked after page handlers, and browser validation can leave credentials filled with `submitted: false`. Requested submission remains distinct from successful authentication.

The [Chromium/Firefox comparison](CREDENTIAL_DETECTION.md) documents remaining gaps. Real Google, CWL/PD Portal and Duo sign-in and physical account-picker selection remain unverified; automatic Save/Update capture for username-first and JavaScript-only flows remains unsupported. The Windows x64 installer and portable ZIP remain unsigned prerelease artifacts. Runtime dependencies are unchanged, with the existing documented CEF security-update lag. Earlier candidate evidence retains its original binary hashes; [release validation](TESTING.md#alpha17-release-validation) records the final version's checks.

The [alpha.17 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.17) publishes both formats and their checksums. All 1,283 runtime hashes and three extracted-package smoke checks passed. [Package evidence](test-results/alpha17-package-smoke.json) and [publication evidence](test-results/alpha17-publication.json) bind the uploaded bytes, successful Windows CI retry and source tag. The first hosted attempt's compiler-download HTTP 500 failure is retained; the native updater downloaded and verified the published installer without running it.

## 0.1.0-alpha.16

Ordinary `brightness(0.6)` hover styling now preserves rendered control references, including Greenhouse Resume/CV and Cover Letter **Attach** buttons. Previously each hover failed as stale and removed unrelated visible controls; both now retain their references and the page's 33 observed nodes. Supported brightness darkening uses conservative text contrast bounds, while unsupported effects and darkened frame embeddings remain withheld. Hidden-content exclusion and post-pointer-move target validation remain enforced.

The Windows x64 installer and portable ZIP remain unsigned prerelease artifacts. Runtime dependencies are unchanged. The [original reproduction and candidate checks](test-results/greenhouse-hover-fix.json) retain their alpha.15 binary hashes; [alpha.16 validation](TESTING.md#alpha16-release-validation) records checks on the rebuilt release. Synthetic uploads verify the approved-file path; a real employer upload remains unverified.

The [alpha.16 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.16) publishes both formats and their checksums. All 1,277 runtime hashes and three extracted-package smoke checks passed. [Package evidence](test-results/alpha16-package-smoke.json) and [publication evidence](test-results/alpha16-publication.json) bind the uploaded bytes, successful Windows CI and source tag; the native updater downloaded and verified the installer without running it.

## 0.1.0-alpha.15

New installations start with **English / 简体中文** selection and a short native tour of browsing, tabs, workspaces and agent controls. The chosen language applies before the first browser tab opens. The tour supports Previous, Next and Skip, remembers completion, and links to the GitHub getting-started guide. **Menu → Quick tour** reopens it; **Menu → GitHub documentation** opens a new Personal tab.

The native shell, Controls, configuration, saved-account prompts, file permissions and update UI now support Simplified Chinese. Later language changes use **Menu → Language / 语言** and apply after restart. Website content and user-provided names retain their original text. Blank-tab labels use the selected language throughout creation and navigation.

This release also includes the rendered-observation fix for decorative box shadows, expanded English and Chinese READMEs, and the original logo artwork. The observation filter preserves hidden-content exclusion and stale-target checks; see the [candidate evidence](test-results/greenhouse-observation-fix.json).

The Windows x64 installer and portable ZIP remain unsigned prerelease artifacts. Runtime dependencies are unchanged. See [installation](GETTING_STARTED.md) and the [alpha.15 validation scope](TESTING.md#alpha15-release-validation).

The [alpha.15 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.15) publishes both formats and their checksums. All 1,273 runtime hashes and three extracted-package smoke checks passed; [package evidence](test-results/alpha15-package-smoke.json) and [publication evidence](test-results/alpha15-publication.json) bind the uploaded bytes, successful Windows CI and source tag. Native update code discovered and verified the public installer without running it. These records were produced after packaging and are separate from the archive documentation.

## 0.1.0-alpha.14

Tabs now have visible **X** buttons and middle-click closure, alongside **Ctrl+W** and sidebar **Delete**. Closing the last tab preserves its workspace. Empty saved workspaces remain in the sidebar after restart; selecting one opens a blank human-owned tab without automatically reloading old pages.

**Menu → Check for updates** opens native Updates. **Install and exit** confirms the human decision, prepares the verified installer suspended, closes Xenon normally and releases its running marker before starting setup. Other running instances still block installation. Profiles, pairing state, fixed-repository checks, exact asset matching and mandatory size/SHA-256 verification remain protected.

The expanded MCP benchmark fixture exposed native date-field filling that reported dispatch without changing the field. Canonical date values are now validated before applying the native setter and script-generated input/change events; ordinary text keeps the existing input path. These are deterministic MCP compatibility checks, not model speed or cost comparisons.

Exact release-build hashes and automated coverage are recorded in [alpha.14 validation](test-results/alpha14-validation.json). Earlier physical UI coverage remains bound to the distinct [local candidate hashes](test-results/workspace-tabs-updater.json); the version bump does not turn those observations into physical checks of the release binary. No production upgrade was installed over the user copy.

The Windows x64 installer and portable ZIP remain unsigned. See [signing preparation](SIGNING.md) for the public-trust setup and packaging changes required for a future signed release.

The [alpha.14 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.14) publishes both runtime formats and matching checksums. All 1,262 runtime hashes and three smoke checks passed; [package verification](test-results/alpha14-package-smoke.json) and [publication verification](test-results/alpha14-publication.json) retain exact assets, tested source and successful Windows CI. Native update code also discovered and verified the public installer without running it. These records were produced after packaging and are not retroactively inserted into the archive.

To upgrade alpha.13 or earlier, download the installer, close all Xenon instances and stop their MCP adapters before running setup. The corrected **Install and exit** flow becomes available after alpha.14 is installed; it cannot alter the older installed updater code.

## 0.1.0-alpha.13

Address and Find command keys now reach their native handlers before Windows dialog translation. Toolbar refresh preserves an address draft when focus moves to Go. Frame painting is buffered, divider hover invalidates only its grip, background tab hover uses gray, and collapsed workspace groups use a chevron. Dashed focus boxes are replaced by a small keyboard-only mark in browser tabs and Controls.

Validation passed 11 native groups, adapter typechecking, 84 adapter/production-script tests, 18 bootstrap tests, five branding checks, 47 isolated installer checks and 75 checks across ten serial live suites. Production UI checks exercised Enter/Go navigation, Find, sidebar resizing, retained form text, workspace chevrons and neutral selections. Exact tested hashes and remaining manual coverage are recorded in [alpha.13 validation](test-results/alpha13-validation.json).

The ZIP passed checksum/inventory verification for all 1,257 runtime files, and all three extracted-package smoke checks passed with the bundled Node adapter. The installer was assembled from that ZIP. Asset hashes and the post-packaging scope are recorded in [alpha.13 package verification](test-results/alpha13-package-smoke.json).

The [alpha.13 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.13) publishes the unsigned Windows x64 installer and portable ZIP with matching checksums. The [publication record](test-results/alpha13-publication.json) binds the uploaded assets, successful Windows CI and exact tested source commit. Post-packaging records are separate from the documentation bundled in the archive.

## 0.1.0-alpha.12

This release replaces the visible Chromium shell with a native Xenon interface while retaining the pinned sandbox bootstrap, isolated workspace profiles and broker boundaries. Download the unsigned installer or portable ZIP from the [alpha.12 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.12), with its matching checksum. See [installation and pairing](GETTING_STARTED.md).

- Grouped vertical tabs, connected selected-tab outlines, rounded icon buttons, hover labels and gray feedback, and saved System/Light/Dark themes. The sidebar supports dragging, keyboard width controls and reset. Dark mode uses charcoal surfaces; Controls lists use neutral gray selections.
- Teal selected-page borders indicate an available agent owner, orange indicates its human-input pause, and gray indicates human or unavailable ownership. Background paused/unowned tabs have no outline. Background page hosts keep rendering, and agent-created tabs do not steal human selection or focus.
- Controls separates Clients, Workspaces and Passwords. Pairing requests have Approve/Deny actions. Named workspace creation opens a blank human-owned tab; separate configuration windows manage renaming, allowed clients, permissions and resources. Selecting a workspace filters a labelled tabs table.
- New paired clients start read-only, with automatic workspace creation disabled and quotas of four workers and four automatic workspaces. Workspace grants narrow the client policy. Automatic workspaces inherit permitted files/folders and exact-HTTPS-origin accounts live; revocation removes inherited access. Native checks cover dispatch, callbacks, late results and indirect downloads. Versioned atomic state migration preserves existing identities, profiles and grants; legacy clients retain their previous capabilities and historical workspaces are exempt from creator quotas.
- Compact native menus provide navigation, find, zoom, bookmarks, history, downloads, printing/PDF, site permissions and third-party notices. Per-workspace encrypted bookmarks/history migrate non-destructively; private records remain memory-only and new protected-authentication visits are omitted.
- A persistent native agent cursor uses bounded smooth movement and revalidated element interiors. Screenshot coordinates stay exact. Human input cancels continuation, authority is checked throughout movement, and held input is balanced safely. Handoff and visual cursor pause/resume add no website input or move the Windows mouse.
- The full matching CEF distribution is updated to `154.0.33+ga03e714` (Chromium `154.0.8037.94`), the newest Windows x64 stable CEF entry checked during release preparation. Its publisher SHA-1 and locally recorded SHA-256 were verified. Chrome's newer `154.0.8037.97/.98` security update is ahead of that available CEF build; this release does not claim to include all of its fixes. See [CEF maintenance](BUILD.md#cef-security-maintenance).

The updated-runtime release build passed 11 native groups, adapter typechecking, 84 adapter/script tests, five branding checks, 65 live checks across eight serial suites and 47 isolated installer checks. See [release validation](test-results/alpha12-validation.json) for exact binary hashes and the retained test-fixture failure. Packaging and publication results are recorded separately in [test scope](TESTING.md).

The earlier refinement build passed 17 production live checks, while the preceding overhaul passed 75 live checks across 10 suites on its separately recorded binaries. [Historical validation](TESTING.md#visual-and-controls-overhaul) retains those hashes and failed-run history. Physical checks of the earlier Dark shell covered hover, icons, frame corners and saved width at 96 DPI; the full physical theme, high-contrast, multiple-DPI/monitor and menu/dialog matrix remains unverified on the release binary.

## 0.1.0-alpha.11

The Windows installer now offers a **program folder chooser** on a fresh installation. Choose an empty, writable folder on a local fixed drive, or keep the default `%LOCALAPPDATA%\Programs\Xenon Browser`. Download the unsigned installer and its SHA-256 file from the [alpha.11 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.11). Portable ZIPs remain available.

Updates reuse the existing installation folder. To relocate an installed copy, including alpha.10, close Xenon and stop its MCP adapters, uninstall through Windows **Installed apps**, then reinstall into the new folder. Uninstall preserves browser data and pairing files; choosing a program folder does not move the separate browser data directory. Update your MCP host's Node and adapter paths after relocation. See [installation and pairing](GETTING_STARTED.md) for examples.

The native update checks, explicit installation decision, unsigned-release limitations and profile-preservation policy are unchanged. See [test evidence and scope](TESTING.md) for validation records.

## 0.1.0-alpha.10

This Windows x64 release adds an **unsigned per-user installer** and native update controls. Download the installer and its SHA-256 file from the [alpha.10 release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.10), or use the portable ZIP. Follow [Get started](GETTING_STARTED.md) for checksum verification, installation and MCP pairing.

Setup installs to `%LOCALAPPDATA%\Programs\Xenon Browser` and creates a Start menu shortcut. Browser profiles, saved accounts and pairing configuration remain separate from the application files; uninstall retains them. Close Xenon and stop its MCP adapters before an upgrade. Setup does not force-close your work and rejects downgrades.

**Xenon Controls → Check for updates** checks the fixed GitHub release repository on demand. Downloading and opening setup are separate human actions. Xenon verifies the installer's size and SHA-256 before launch; the alpha remains unsigned, so this trusts GitHub and the release maintainers rather than an Authenticode publisher. Updating a portable copy installs the new version into the standard per-user location; it does not overwrite the portable folder.

Focused validation covered native updater boundaries, isolated installer lifecycle checks, the native Updates window, bootstrap branding and an extracted-package smoke test. The available-update UI and a future production upgrade have not been exercised end to end. Unrelated browser acceptance suites were not repeated for this change; see [test evidence and scope](TESTING.md) for the release-specific records and limits.

## 0.1.0-alpha.9

First public Windows x64 alpha of Xenon Browser. Download the **unsigned** browser ZIP and its SHA-256 file from the [GitHub release](https://github.com/Xero-05/xenon-browser/releases/tag/v0.1.0-alpha.9). Extract the entire archive; no installer or automatic updater is included.

### Included

- Sandboxed Chromium/CEF browser with persistent isolated workspaces and native Xenon controls.
- External stdio MCP clients, reusable workers, automatic creator ownership and concurrent work across tabs.
- Permission-only handoff on the same live tab, fresh-evidence requirements and temporary pauses for human page input.
- Rendered viewport observations, screenshots, guarded page actions, dialogs and permitted file transfers.
- Native DPAPI-encrypted saved-account vault, CSV import, supported-form Save/Update and human fill prompts, and account grants for agents.
- Blank startup, explicit session restoration, workspace removal, and Xenon branding based on the supplied logo.
- Setup, user and agent guides, contributor instructions, Windows CI and retained upstream license notices.

The public package refresh adds documentation and attribution to the locally tested alpha.9. Browser, CEF, Node and adapter executable payloads are unchanged. The earlier local archive is not the public artifact; use the checksum attached to the public release.

### Validation and limits

Local alpha.9 validation passed 76 live browser checks, seven native tests, 14 adapter tests, 32 login-monitor tests, 24 human-autofill script tests and five bootstrap-resource checks. The release archive has a per-file SHA-256 manifest and is checked with an extracted-package smoke test. See [test evidence and scope](TESTING.md) and [Windows CI runs](https://github.com/Xero-05/xenon-browser/actions/workflows/windows.yml).

The pinned CEF build was verified against the upstream Windows stable index during publication preparation. Updates remain manual; a past stable check does not establish future security currency.

This is experimental software. Real-site authentication compatibility and the full physical credential-picker workflow are not universally verified. MFA, passkeys, CAPTCHA and unusual forms require human handling. Hidden-text filtering cannot make a model immune to prompt injection. There is no independent security audit, proprietary DRM guarantee, broad extension guarantee, cloud sync or built-in model. Some inherited Chromium menus remain. See [security boundaries](SECURITY.md).

Follow [Get started](GETTING_STARTED.md) for installation and MCP pairing, [the user guide](USER_GUIDE.md) for daily controls, and [the agent guide](AGENT_GUIDE.md) for a copyable host instruction template.
