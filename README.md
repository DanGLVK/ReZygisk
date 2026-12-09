# ReZygisk

[Español(Argentina)](/READMEs/README_es-AR.md)|[Bahasa Indonesia](/READMEs/README_id-ID.md)|[Português Brasileiro](/READMEs/README_pt-BR.md)|[Українська](/READMEs/README_uk-UA.md)|[Tiếng Việt](/READMEs/README_vi-VN.md)|[فارسی](/READMEs/README_fa-IR.md)|[简体中文](/READMEs/README_zh-CN.md)

> [!IMPORTANT]
> **This is a NoMount-oriented fork.** It is intended for users of [NoMount](https://github.com/maxsteeel/nomount), which injects files without creating mounts. This fork performs no per-process mount or unmount handling and **never creates mount points**: the per-process mount namespace switching and DenyList unmount logic were removed. Mount hiding and redirection are left to NoMount and the root implementation.
>
> As a result, `PROCESS_ON_DENYLIST` is never reported and `FORCE_DENYLIST_UNMOUNT` is a no-op. On KernelSU, the `kernel_umount` feature is kept disabled so KernelSU does not perform per-process mount hiding (which leaves mount ID gaps); NoMount handles hiding without mounts. On APatch, its own exclude handling applies; on Magisk, DenyList is not enforced by this module.
>
> The ptracer detaches from `init` shortly after the supported Zygotes are injected and the monitor then exits, so it does not stay as a permanent tracer or process. The WebUI Actions tab was removed because there is no monitor left to control. Zygisk will not be re-injected after a Zygote restart until you reboot.

ReZygisk is a fork of Zygisk Next, a standalone implementation of Zygisk, providing Zygisk API support for KernelSU, APatch and Magisk.

The codebase has been rewritten to C entirely, bringing not only a much cleaner codebase that is easier to follow, but also a lighter binaries that are also faster. Custom linkers also have been introduced to future-proof ReZygisk against future detections, not using system linker at all in normal circunstances, defeating any linker-based detection.

## Why?

The latest releases of Zygisk Next are not open-source, reserving entirely the code for its developers. Not only does that limit our ability to contribute to the project, but also impossibilities the audit of the code, which is a major security concern, as Zygisk Next is a module that runs with superuser (root) privileges, having access to the entire system.

The Zygisk Next developers are famous and trusted in the Android community, however, this doesn't mean that the code is not malicious or vulnerable. We (PerformanC) understand they have their reasons to keep the code closed-source, but we believe the contrary.

## Advantages

- FOSS (Forever)

## Hardening in this fork

### Ptrace monitor

ReZygisk needs a ptracer attached to `init` during boot so it can inject the loader into the Zygotes. Upstream keeps that tracer (and its monitor) alive for the whole uptime, both to re-inject after a Zygote restart and to serve the WebUI Actions tab.

This fork treats the tracer as a boot-time tool:

- it detaches from `init` after every known Zygote has been injected;
- the monitor waits briefly for the last injection, then exits;
- the Actions tab is gone because there is no monitor left to control.

What this fixes: the device no longer carries a permanent root tracer/monitor process and its control surface just to keep Zygisk alive. The trade-off is explicit: if a Zygote is restarted, Zygisk is not re-injected until the next reboot.

In Duck Detector this is the **Zygisk** card's **init ptrace (I/O)** and **zygote ptrace (I/O)** checks — the “calibrated init or zygote ptrace I/O evidence” strong signal. While the monitor is attached, `init` and the app's parent Zygote are traced; after the detach there is no traced `init` or Zygote for those probes to calibrate against. The app's own `TracerPid` is unaffected either way, because the tracer targets `init` and the Zygotes, not the app process.

### Zygote heap cleaner

The platform zygote parses every app-start command in Java. Each argument becomes a `java.lang.String` in the zygote's heap (`--package-name=…`, `--nice-name=…`, `--app-data-dir=…`, `--seinfo=…`, `--invoke-with`, …). After the fork those strings are garbage, but the zygote rarely collects them, and every later child inherits the zygote's Java heap through copy-on-write. A freshly bound isolated process — or any app that can take a heap dump — can therefore read the launch arguments of processes it never launched.

This is **not a Zygisk detection**, and Zygisk does not create it. The residue is stock platform-zygote behaviour: the Java command parser leaves the argument strings alive for every later child whether or not any root framework is installed. It is an information-disclosure bug in the launch path, not an injection artifact. Zygisk is simply the right place to clean it: it already runs inside the zygote and owns the process-start hook, so the parent's heap can be fixed once for all children instead of adding a per-app or per-detector workaround.

The cleaner captures the complete argument strings as they are parsed and, once the fork command has been fully handled, resolves the corresponding `String` objects through the loaded `libart.so` and zeroes their inline value bytes. It deliberately does **not** change `String.count`: ART's HPROF heap walker derives the object size from that field, so shortening it makes the walker step into the inline value and crash the dump. The value is blanked while the object shape, length and HPROF record stay valid.

What this fixes: launch arguments are gone from the parent zygote's heap for every later child, not just hidden from a package-name filter. The launched process keeps its own copy (taken at `fork()`), so normal process startup is unchanged. If the ART layout or symbols are not available the cleaner disables itself instead of guessing; the fallback is the old, unscrubbed behaviour.

Duck Detector's **Zygote heap residue** card surfaces this disclosure; it is a detector for the bug, not a Zygisk fingerprint. Its **Startup argument matching** method reads complete `--package-name=`, `--nice-name=` and `--app-data-dir=` strings from a fresh isolated process's HPROF and reports them as an `Argument trace`. Before the cleaner, the card listed the KernelSU manager package from the inherited zygote heap; after it, the same card reports `Startup argument strings: 0` and `Traces: Inconclusive`. The cleaner also defeats any other heap-dump based reading of those launch arguments, not only this card's catalog.

## Dependencies

| Tool            | Description                            |
|-----------------|----------------------------------------|
| `Android NDK`   | Native Development Kit for Android     |

### C Dependencies

| Dependency  | Description                   |
|-------------|-------------------------------|
| `PLTI`      | Simple PLT Hook for Android   |
| `CSOLoader` | SOTA Linux custom linker      |

## Installation

### 1. Select the right zip

The selection of the build/zip is important, as it will determine how hidden and stable ReZygisk will be. This, however, is not a hard task:

- `release` should be the one chosen for most cases, it removes app-level logging and offers more optimized binaries.
- `debug`, however, offers the opposite, with heavy logging and no optimizations, For this reason, **you should only use it for debugging purposes** and **when obtaining logs for creating an Issue**.

As for branches, you should always use the `main` branch, unless told otherwise by the developers, or if you want to test upcoming features and are aware of the risks involved.

### 2. Flash the zip

After choosing the right build, you should flash it using your current root manager, like Magisk or KernelSU. You can do this by going to the `Modules` section of your root manager and selecting the zip you downloaded.

After flashing, check the installation logs to ensure there are no errors, and if everything is fine, you can reboot your device.

> [!WARNING]
> Magisk users should disable built-in Zygisk, as it will conflict with ReZygisk. This can be done by going to the `Settings` section of Magisk and disabling the `Zygisk` option.

### 3. Verify the installation

After rebooting, you can verify if ReZygisk is working properly by checking the module description in the `Modules` section of your root manager. The description should indicate that the necessary daemons are running. For example, if your environment supports both 64-bit and 32-bit, it should look similar to this: `[Monitor: ✅, ReZygisk 64-bit: ✅, ReZygisk 32-bit: ✅] Standalone implementation of Zygisk.`

## Translation

There are currently two different ways to contribute translations for ReZygisk:

- For translations of the README, you can create a new file in the `READMEs` folder, following the naming convention of `README_<language>.md`, where `<language>` is the language code (e.g., `README_pt-BR.md` for Brazilian Portuguese), and open a pull request to the `main` branch with your changes.
- For translations of the ReZygisk WebUI, you should first contribute to our [Crowdin](https://crowdin.com/project/rezygisk). Once approved retrieve the `.json` file from there and open a pull request with your changes -- adding the `.json` file to the `webroot/lang` folder and your credits to the `TRANSLATOR.md` file, in alphabetic order.

## Support

For any question related to ReZygisk or other PerformanC projects, feel free to join any of the following channels below:

- Discord Channel: [PerformanC](https://discord.gg/uPveNfTuCJ)
- ReZygisk Telegram Channel: [@rezygisk](https://t.me/rezygisk)
- PerformanC Telegram Channel: [@performancorg](https://t.me/performancorg)
- PerformanC Signal Group: [@performanc](https://signal.group/#CjQKID3SS8N5y4lXj3VjjGxVJnzNsTIuaYZjj3i8UhipAS0gEhAedxPjT5WjbOs6FUuXptcT)

## Contribution

It is mandatory to follow PerformanC's [Contribution Guidelines](https://github.com/PerformanC/contributing) to contribute to ReZygisk. Following its Security Policy, Code of Conduct, and syntax standard.

## License

ReZygisk is licensed under [AGPL 3.0](./LICENSE). You can read more about it on [Open Source Initiative](https://opensource.org/licenses/AGPL-3.0).
