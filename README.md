# SpecsViewer

**SpecsViewer** is a free Windows hardware information and testing tool: it shows detailed CPU, GPU, RAM and motherboard specs with live sensors, benchmarks the CPU and GPU, stress-tests the CPU, RAM and GPU for stability (overclock / undervolt validation) and checks the security of the PC — Secure Boot, TPM, virtualization-based security, CPU vulnerabilities (Spectre, Meltdown, MDS) and Windows protection settings.

It is written in **C** (C99) with **GLFW3**, **Nuklear** and **GLAD** for the interface, reads NVIDIA, AMD and Intel GPUs through their driver libraries (**NVAPI**, **ADLX**, **IGCL**) and uses **WinRing0** for low-level hardware access (temperatures, voltages, MSRs).

| CPU | GPU |
|---|---|
| ![CPU information](resources/screenshots/cpu.png) | ![GPU information](resources/screenshots/gpu.png) |
| **Benchmark** | **RAM stability test** |
| ![CPU benchmark](resources/screenshots/benchmark.png) | ![RAM stability test](resources/screenshots/ram-test.png) |
| **Security check** | **CPU vulnerabilities and Windows protection** |
| ![Security check with fix instructions](resources/screenshots/security.png) | ![CPU vulnerabilities and Windows protection](resources/screenshots/security-checks.png) |

## Download

Ready builds are on the [Releases](https://github.com/Elarnn/SpecsViewer/releases) page:

- `SpecsViewer.zip` — the program. Unpack it anywhere and start `specsviewer.exe`.
- `updater.zip` — the updater used by the built-in update check.
- `WinRing0x64.zip` — the WinRing0 driver files (already included in `SpecsViewer.zip`).

> SpecsViewer uses **WinRing0** for low-level hardware access. It may cause antivirus warnings. I recommend adding the program folder to antivirus exclusions.

> It is recommended to run SpecsViewer as Administrator for the most complete results — see [Run as administrator](#run-as-administrator).

---

## Main Features

### Hardware overview

SpecsViewer collects and displays detailed information about the main PC components:

- CPU model and vendor
- CPU cores and threads
- CPU base and current frequency
- RAM information
- Motherboard and BIOS information
- GPU information
- General system data

The goal is to provide a clear overview of the current platform without requiring the user to manually search for this information in different system tools.

---

### CPU information

The application analyzes processor data using low-level CPU instructions and system APIs.

It can show key CPU characteristics such as:

- CPU brand string
- Core and thread count
- Supported CPU features (instruction sets)
- Cache sizes and associativity
- Base frequency and the current effective frequency
- CPU temperature and Core VID (the core voltage requested by the CPU), read via MSR (administrator mode)
- Switching between processors on multi-socket systems (click the CPU name, marked with a dropdown arrow)

---

### RAM information

SpecsViewer shows the amount, type, frequency, module and channel count of the installed memory, the module and DRAM chip manufacturers.

The DRAM voltage configured by the firmware (SMBIOS "Configured Voltage") is shown when the BIOS reports it; on most boards this reflects the value set in BIOS or by the active XMP profile.

---

### Motherboard and BIOS/UEFI information

The program collects platform-level information related to the motherboard, firmware, and system configuration.

This is important because many security mechanisms depend not only on the operating system, but also on firmware and motherboard configuration.

---

### GPU information

SpecsViewer reads graphics cards through the vendor driver libraries, loaded at runtime from the installed driver:

- **NVIDIA** — NVAPI: clocks, memory type, bus width and bandwidth, PCIe width, architecture and die, temperatures.
- **AMD** — ADLX (Adrenalin driver): memory size and type, PCIe width, load, clocks, temperature, power, fan speed.
- **Intel** (Arc and integrated Xe) — Intel Graphics Control Library: memory, clocks, temperature, power, fan speed.

For every adapter, including those the vendor libraries do not support, Windows itself provides the GPU load, the used memory and, where the driver reports them, the temperature and clocks.

When several graphics adapters are present (for example an integrated GPU next to a discrete one, or two discrete cards), the active adapter can be switched by clicking the adapter name on the GPU page (it is marked with a dropdown arrow).

---

### Sensors and in-game overlay

The **Sensors** page draws live graphs of CPU and GPU load and temperature and RAM usage. **Show overlay** puts a transparent, click-through, always-on-top widget with these metrics in the corner of the screen, on top of games in fullscreen-optimized mode; **Advanced information** adds small load graphs to it.

The overlay also shows the **frame rate** (FPS and frame time) of the game or program in front while it draws frames. It is measured like PresentMon or the Xbox Game Bar do, from the Present events Windows reports (DirectX 9–12, OpenGL, Vulkan), so nothing is injected into the game and anti-cheat systems are not involved.

Closing the window quits SpecsViewer, except while the sensor overlay is on: then the program keeps running in the background with an icon among the hidden tray icons, so the overlay stays on screen. Click the icon to open the window again; right-click it to toggle the overlay or to exit. Launching SpecsViewer again (from a shortcut, for example) brings up the running window instead of starting a second copy.

---

### Benchmark

SpecsViewer includes a benchmark section for testing CPU performance.

The benchmark gives the user a quick way to estimate the current performance state of the machine and compare results after hardware, driver, or configuration changes. Results can be submitted to the server and compared with other CPUs.

**How the score is built (kernel v2, since 2.2):**

- Five sub-tests with fixed working sets, each with a different performance profile: **Integer** (Murmur3-style hashing, 4 interleaved lanes), **Float** (32x32 double matrix multiply), **Memory** (random pointer chasing over 512 KB, 4 chains), **Sort** (quicksort of 2048 ints, branch-heavy) and **Scalar** (dependent sqrt / xorshift chains, pure latency).
- Each sub-test runs for an equal time slice, first on one thread (single-thread score), then on every logical processor (multithread score).
- The score is the **geometric mean** of the five sub-test rates, normalised so that the calibration CPU (Intel Core i5-11400H) gets 1000 points in single-thread. Every sub-test has the same weight, so a CPU cannot win on a single code pattern; in particular the score no longer tracks clock frequency alone.
- On hybrid CPUs the single-thread worker is kept on the fastest core class (P-cores); on systems with more than 64 logical processors the workers are spread over all processor groups.
- The same binary (SSE2 baseline) runs on every machine; no runtime CPU dispatch.
- Results are verified while the benchmark runs: every 128th kernel call of each thread starts from the same data and a fixed seed, and its output is compared with a reference. The check call does normal work and counts toward the score, so the overhead stays below the run-to-run noise. A result with calculation errors is marked invalid and cannot be submitted.

Results recorded with the previous kernel (versions before 2.2) are in different units and are not comparable; the reference list hides them.

---

### CPU stability test

The **Bench** page has a stability test in the **CPU** section, under the benchmark. It loads every logical processor and checks every result. It is meant for validating an overclock or undervolt: a CPU that is slightly unstable often keeps running but computes wrong values.

- One worker thread is pinned to each logical processor, so an error is attributed to a specific thread and physical core (P/E cores are marked on hybrid CPUs).
- Before the load starts, reference results are computed twice on one thread. During the test every work unit is compared with its reference; any difference is a calculation error.
- Tests: **Integer** (64/128-bit multiply, rotate, divide), **Float** (double precision chaotic map and square roots: one wrong bit changes the final result completely), **AVX2 / FMA** (256-bit FMA, the heaviest power and heat load, available when the CPU supports AVX2), **Cache / RAM** (write and verify a random pattern, 4 MB per thread) and **Mixed** (all of them in turn, so the load and power keep changing).
- Duration: presets from 5 minutes to 3 hours, **Custom** (any number of minutes) or **Unlimited** (runs until Stop, i.e. a stress test with error checking); optional stop on the first error. The settings are saved in the config.
- WHEA-Logger events from the Windows System log (hardware errors corrected by the CPU) are counted during the run and reported separately.
- The page shows CPU temperature, Core VID, frequency and load with their extremes during the run; temperature and VID need full mode (administrator).

---

### RAM stability test

The **RAM** section of the **Bench** page stress-tests the memory and catches memory errors — for checking XMP / EXPO profiles, manual timings and memory controller voltages, or a suspected faulty module.

- The test takes 50 to 90% of the free memory and locks it in RAM where Windows allows it, so the page file is not tested instead of the RAM.
- One worker thread per logical processor writes patterns into 64 MB blocks (far larger than any CPU cache) and reads them back: **Random data**, **Moving inversions**, **Address** (every word holds its own address), **Bit patterns** (checkerboard, walking ones and zeros), **Block copy** (full bandwidth) or **Mixed** (all of them).
- Every wrong word is logged with its position in the tested memory and the flipped bits; a value that is right when read again is marked as a read error.
- Durations like the CPU test, optional stop on the first error, WHEA events are counted.

The benchmark, the CPU test and the RAM test cannot run at the same time.

---

### GPU stress test and benchmark

The **GPU** section of the **Bench** page loads the graphics card to 100% in its own window, like a classic "power virus" test, and checks that it computes correctly. The test runs on **OpenCL**, so it also works on cards without a graphics adapter (compute-only drivers, mining boards such as the P102-100). The **GPU** list of the section picks the card to test, so any card of a multi-GPU system can be tested; a card whose driver offers no OpenCL is marked and cannot be picked to run. The temperature and other sensors always follow the card under test.

- The card computes the scene at the chosen resolution (720p to 4K); a scaled-down copy is shown in the window with FPS, time, temperature, load, clock and errors on top. The copy is read back alongside the work, so a card on a narrow PCIe link is measured at its own speed. Closing the window stops the test; minimizing it keeps the load.
- The scene: an oval Moebius strip in a bright empty space, lit by a wide beam of sunlight from above that circles around it, so the light and the shadows come from every side in turn. Everything is ray traced in an OpenCL kernel and runs on any GPU with an OpenCL driver (NVIDIA, AMD, Intel), without vendor libraries.
  - **Iridescent shell**: the strip is covered with domed cells (a 3D cellular pattern, seamless across the twist) with a glossy thin-film coating whose colour shifts with the view angle; reflections of the floor and the sky, sun glints.
  - **Volumetric light**: the beam is traced through dusty air, sample by sample, each with its own shadow ray, so the strip casts a visible shadow inside the beam; dust motes float in the light.
  - Soft shadows of the strip on the floor.
- **Start stress test**: full load for 5 minutes to 3 hours, a custom time or **Unlimited**.
- **Run benchmark**: two parts of 30 seconds, each after a short warm-up.
  - **Render**: the same scene at 1920x1080; counts the frames.
  - **Matrix** (matrix math): a small neural network (a multilayer perceptron, 32 inputs, five layers of 128 neurons) with weights made from a fixed seed paints abstract pictures of 512x512 that develop from noise in 40 steps, like an image generator; the finished ones appear beside the current one. Every step is a full network pass for every pixel (about 37 billion floating-point operations, mostly matrix products: the work AI accelerators are built for); counts the steps. Fast cards generate a batch of 4 or 16 pictures at once, shown as a grid, so a batch takes a second or two to develop; the score counts the steps of each picture either way. No model is downloaded: the network is untrained, so the pictures are abstract, but the load is real.
  - On NVIDIA cards from the RTX 20 series on (CUDA compute capability 7.5+), the matrix part runs on the **tensor cores** through CUDA: matrix products in FP16 with FP32 sums, like real AI inference. CUDA comes with the NVIDIA driver (nvcuda.dll); the kernels are generated by the program as PTX and compiled by the driver, so no CUDA toolkit is needed. The network and the pictures are the same as on OpenCL. Older NVIDIA cards without tensor cores (GTX 900 / 10 series, P102-100 and the like, compute capability 5.0 to 7.4) run it through CUDA too, as plain FP32 matrix products on their ordinary cores, which is why they score far lower in this part. AMD and Intel cards run it through OpenCL.
  - Each part is scored against a reference card (RTX 3060 Laptop GPU = 1000 points); the **score** is the geometric mean of both, the two part scores are shown next to it. A clean result (no calculation errors) can be **submitted to the server** together with the name and memory size of the card. The **reference card** is chosen before the run, above the bars, from the server's list of medians (the same model as yours by default, else the RTX 3060 Laptop GPU); two bars, **Render** and **Matrix**, compare each part with it.
- Error detection without lowering the load: between frames a kernel with integer and floating-point chains is compared with a reference taken at the start, and in the matrix part every 16th step is computed twice and must match to the bit (**core errors**); in **Shader + VRAM** mode most of the video memory is filled with a pattern and verified chunk by chunk (**VRAM errors**). A driver reset or a failed OpenCL or CUDA command ends the test as a failure. The event log under the results appears only when something went wrong.
- **Stop when the GPU reaches** a temperature (on by default, 90 °C) protects laptops and weak cooling; it works on every page of the program.

The GPU stress test can run together with the CPU and RAM tests for a full-system load; the GPU benchmark runs alone.

---

### Security check

The **Secure** page scans the PC and shows every check as a coloured row; a click on a row explains what the check means and, when it is not passing, how to fix it. Options that are set in the firmware offer a **Restart into UEFI settings** button.

- **Hardware protection** — UEFI boot mode, Secure Boot, TPM 2.0, BitLocker, virtualization-based security, Memory integrity (HVCI), kernel stack protection (CET), NX / DEP, SMEP.
- **Firmware & TPM** — BIOS version and age, CPU microcode revision, virtualization (VT-x / SVM) in the firmware, the Secure Boot 2023 certificates (the 2011 ones expired in 2026), TPM vendor, spec revision and firmware version.
- **CPU vulnerabilities** — Spectre v1 / v2, Meltdown, Speculative Store Bypass, L1 Terminal Fault, MDS, MMIO Stale Data, Branch History Injection and the state of their Windows mitigations.
- **Windows protection** — antivirus and virus definitions, firewall, User Account Control, SmartScreen, LSA protection, the vulnerable driver blocklist, Windows version support and the last installed update.

The **hardware protection rating** summarises the hardware checks and lists what lowers it. **Save report** writes the whole scan, with the fix instructions, to a text file — handy for a support request or a forum post.

The rating is not meant to replace professional security auditing, but it gives a quick summary of whether the system looks properly configured.

---

### Autoupdate

SpecsViewer also includes an auto-updater. It can check for newer versions of the program, download the latest release, and update the application files, helping users keep SpecsViewer up to date without manually replacing files.

---

## Run as administrator

Without administrator rights SpecsViewer runs in **user-mode**: CPU temperature, Core VID and a few security details (LSA protection, TPM type) are not available. To start it with full access every time, open the properties of `specsviewer.exe`, tick **Run this program as an administrator** on the **Compatibility** tab and press **Apply**:

![Run as administrator](resources/screenshots/instructions.png)
