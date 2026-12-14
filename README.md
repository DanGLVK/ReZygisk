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

The same reasoning applies to what the platform itself leaks. Android's zygote keeps the complete launch arguments of every Java-parsed process start alive in its heap, and every later child inherits them through copy-on-write, so any app that can take a heap dump can read the package names, data directories and SELinux details of processes it never launched. That is an information disclosure bug in the platform, independent of any root framework, and this fork cleans it up in the zygote (see [Hardening in this fork](#hardening-in-this-fork)).

## Advantages

- FOSS (Forever)

## Hardening in this fork

Two changes, both about what the device leaves behind. Neither is a Zygisk detection.

### Ptrace monitor: boot-time only

ReZygisk needs a tracer on `init` to inject the loader into the Zygotes. Upstream keeps it (and the monitor) alive for the whole uptime to re-inject after a Zygote restart and to serve the WebUI Actions tab. This fork detaches after every known Zygote is injected, the monitor exits, and the Actions tab is removed because there is nothing left to control.

Trade-off: a Zygote restart is not re-injected until the next reboot.

### Zygote heap cleaner

The zygote parses each app-start command in Java, so every argument becomes a `java.lang.String` in its heap. Those strings are garbage after the fork, but the zygote rarely collects them, and later children inherit them through copy-on-write. Any app that can take a heap dump can read the launch arguments of processes it never launched: that is an information disclosure in the platform launch path, not a Zygisk artifact. It is cleaned here because the zygote is the one place where the fix covers every later child.

The cleaner stashes the full argument lines from `nativeNextArg()`, and once the command is handled it blanks the inline value of each `String` through the loaded `libart.so`. It deliberately leaves `String.count` alone: HPROF's heap walker derives the object size from it, and shrinking it makes the walker read past the object and crash the dump. If the ART layout cannot be resolved, it disables itself rather than guessing.

The launched process keeps its own copy from `fork()`, so startup is unchanged.

### See also: Duck Detector

- **Zygisk -> init/zygote ptrace (I/O)** observes the tracer on `init` and the parent Zygote; after auto-detach there is no traced target to calibrate against. The app's own `TracerPid` is unaffected.
- **Zygisk -> pthread_key destructor residue** used to fire because the cleaner's per-thread stash was a `__thread` variable: the NDK compiles thread locals as emulated TLS, which registers a pthread key whose destructor is compiler-rt code inside `libzygisk`. Every child inherits that key, and the library is unmapped after specialization, so the slot stayed active while its destructor pointed at freed code. The stash now rides a pthread key with a NULL destructor, which is what closes the finding: the probe and Bionic's thread-exit path both skip a slot that has no destructor. Releasing the per-thread state after each command and deleting the key during child cleanup are hygiene — they return the memory and the slot, not the detection.
- **Zygote heap residue -> startup argument matching** reads the inherited argument strings; it now reports `Startup argument strings: 0` (Inconclusive) instead of naming the KernelSU manager package.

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
