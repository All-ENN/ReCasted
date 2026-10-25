# Visual Comparison Gallery: shadPS4 vs ReCasted

Side-by-side rendering comparisons demonstrating ReCasted's rendering pipeline and hardware compatibility advantages.

---

## 1. Desktop PC Comparison (NVIDIA RTX 3070)

- **Preset:** 1080p @ 60 FPS
- **Mode:** Full readbacks (`RC_READBACK=1`, `RC_READBACK_LINEAR=1`)
- **Hardware Specifications:** AMD Ryzen 5 5600, 32 GB DDR4-3600 MHz, NVIDIA GeForce RTX 3070

| shadPS4 | ReCasted |
|:---:|:---:|
| ![shadPS4 PC](gallery/ShadPS4-PC.png) | ![ReCasted PC](gallery/ReCasted-PC.png) |

---

## 2. Intel GPU / iGPU Comparison (Intel Iris Xe G7)

- **Preset:** 1080p @ 30 FPS
- **Mode:** Full readbacks (`RC_READBACK=1`, `RC_READBACK_LINEAR=1`)
- **Hardware Specifications:** Intel Core i5-1145G7, Intel Iris Xe Graphics G7 (96 EU), 16 GB LPDDR4X-4266 MHz
- **Technical Context:** Illustrates the shadPS4 Wave64 emulation issue on Intel GPU/iGPU architectures versus ReCasted's fully compliant, vendor-agnostic pipeline.

| shadPS4 (Intel Wave64 Issue) | ReCasted (Clean Pipeline) |
|:---:|:---:|
| ![shadPS4 Intel](gallery/ShadPS4-Intel.png) | ![ReCasted Intel](gallery/ReCasted-Intel.png) |
