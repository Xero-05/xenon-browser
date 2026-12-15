# Third-party notices

Xenon source is Apache-2.0. This license does not replace the licenses of its dependencies.

Release packages from 0.1.7 on use the H.264/AAC source build described here.
It uses the CEF and Chromium revisions and
build-tool pins in `cef.mediaSourceBuild` in `dependencies.lock.json`. The current
recipe uses Windows GPU H.264 decoding and Windows Media Foundation AAC decoding,
with `proprietary_codecs=true`, `ffmpeg_branding=Chromium`, and the pinned
`scripts/patches/cef-windows-codecs.patch`. The additional pinned
`scripts/patches/cef-video-frame-release-priority.patch` changes Windows GPU
scheduling for fenced video frame recycling in the same Chromium source, and
`scripts/patches/cef-background-frame-rate.patch` lets CEF pace windowed
browsers through Chromium's frame-sink throttling;
the upstream BSD-style license and notices remain applicable.
FFmpeg H.264/AAC software decoders and
the bundled OpenH264 implementation are disabled; Windows codec DLLs are not
redistributed. The previous `ffmpeg_branding=Chrome` build included software
decoders and is distinct from this recipe. Retain the generated CEF license,
Chromium credits and `xenon-codec-build.json` build provenance. This technical
configuration is not a determination of patent licensing obligations. See
[CEF's codec guidance](https://github.com/chromiumembedded/cef/issues/3559) and
the [source-build instructions](docs/BUILD.md#website-video-codecs). The FFmpeg
command-line tool used to generate synthetic test media is not a Xenon runtime
dependency and is not included in browser packages.

Xenon's engine build uses the revisions and build-tool pins in
`cef.engineSourceBuild`. It applies only
`scripts/patches/cef-video-frame-release-priority.patch` and
`scripts/patches/cef-background-frame-rate.patch` to that CEF and Chromium source.
It keeps `proprietary_codecs=false` and `ffmpeg_branding=Chromium`, so H.264 and AAC
are not enabled, as in the stock CEF distribution. Packages built with it carry
its `xenon-engine-build.json` provenance and the generated CEF license and
Chromium credits. The upstream BSD-style licenses and notices remain applicable.
CI-built packages use the stock CEF distribution until `cef.engineArchive` in
`dependencies.lock.json` pins this build; see
[Xenon engine releases](docs/BUILD.md#xenon-engine-releases).

| Component | Pinned version | License and provenance |
| --- | --- | --- |
| Chromium Embedded Framework | 158.0.7+g8900448, Chromium 158.0.8127.108 | BSD-style; [CEF project](https://github.com/chromiumembedded/cef), [license copy](third_party/licenses/CEF-LICENSE.txt). Copyright Marshall A. Greenblatt; portions copyright Google Inc. Runtime includes `CEF-LICENSE.txt`. |
| Chromium and bundled libraries | Matching CEF distribution (stock, or Xenon's engine build of the same revisions) | BSD-style Chromium license and multiple third-party licenses; [Chromium project](https://www.chromium.org/), [source](https://chromium.googlesource.com/chromium/src/). Runtime includes the complete `Chromium-CREDITS.html` supplied by CEF, including copyright notices and license texts. |
| SQLite | 3.53.4 | [Public domain](https://www.sqlite.org/copyright.html); official amalgamation. |
| nlohmann/json | 3.12.0 | [MIT](https://github.com/nlohmann/json/blob/v3.12.0/LICENSE.MIT); copyright Niels Lohmann. |
| Node.js | 24.16.0 | MIT and bundled dependency licenses; [Node.js](https://nodejs.org/), [complete license copy](third_party/licenses/NODE-LICENSE.txt). The runtime includes `runtime/NODE-LICENSE.txt`. |
| MCP TypeScript SDK | 2.3.1 | [Official SDK](https://github.com/modelcontextprotocol/typescript-sdk). The distributed [license text](third_party/licenses/MCP-SDK-LICENSE.txt) describes an MIT to Apache-2.0 transition: new code/specification contributions use Apache-2.0, older contributions without relicensing consent retain MIT, and documentation contributions excluding specifications use CC-BY-4.0. Runtime packages are `@modelcontextprotocol/server` and `@modelcontextprotocol/core`; `client` is development-only. Package metadata says Apache-2.0 from 2.3.0, but the license text is unchanged; retain the full upstream text. |
| Zod | 4.6.7 | [Zod](https://github.com/colinhacks/zod), [MIT license copy](third_party/licenses/ZOD-LICENSE.txt); copyright Colin McDonnell. |
| TypeScript | 5.9.3 | [TypeScript](https://github.com/microsoft/TypeScript), Apache-2.0 with upstream third-party notices; build-only dependency. |
| Inno Setup | 7.1.0 | [Inno Setup](https://jrsoftware.org/), copyright Jordan Russell and Martijn Laan; [license copy](installer/INNO-SETUP-LICENSE.txt). The pinned compiler builds the Windows setup executable, which includes Inno Setup's installer runtime and attribution. Runtime packages retain the license in `licenses/INNO-SETUP-LICENSE.txt`. |
| cross-spawn | 7.1.2 | [MIT](https://github.com/moxystudio/node-cross-spawn/tree/v7.1.2). Development-only dependency of the MCP test client. The installed package includes the license. |
| Node TypeScript declarations | `@types/node` 24.10.1; `undici-types` pinned in npm lockfile | MIT; development-only packages from [DefinitelyTyped](https://github.com/DefinitelyTyped/DefinitelyTyped) and [Undici](https://github.com/nodejs/undici). License files accompany the installed packages. |

Production npm packages, their metadata and upstream license files are retained in the release's `node_modules/`. See `npm-dependencies.json` in the release for the exact runtime dependency inventory and `package-lock.json` for integrity digests. Test/development dependencies are not shipped in the runtime ZIP.

The source tree retains selected upstream license texts under `third_party/licenses/`; the release copies that directory to `licenses/`. When reading this document inside an extracted release, use that directory for the license-copy links above. The complete Chromium credits and Node license cover their bundled dependencies, not just the headline projects. Keep these notices and all accompanying license files when redistributing Xenon. Dependency license terms remain applicable; Xenon's Apache-2.0 license does not relicense upstream code.

Xenon modifies the copied CEF bootstrap's icon/version resources for branding. It does not modify its executable code, manifest or sandbox entry point. See [branding provenance and verification](docs/BRANDING.md). The Xenon artwork is supplied for this project; its provenance is documented in [assets/branding/README.md](assets/branding/README.md).

The architecture draws on CEF's Chrome runtime and request contexts, the official MCP SDK's transport compatibility, and browser automation's practice of combining accessibility evidence with visual evidence. These references do not imply endorsement by their maintainers. Chromium trademarks and third-party product names remain the property of their owners.
