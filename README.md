# LG V30 (joan) FTM4 Touch Driver for Windows on ARM

A KMDF touch driver that brings the **STM FTM4** touch controller on the LG V30 (MSM8998, codename *joan*) to life under Windows 10 ARM64, and exposes it to Windows as a **standard HID multi-touch screen** through the Virtual HID Framework (VHF).

No user-mode helper, no polling service: the driver owns a kernel thread that polls the controller and submits HID reports itself.

---

## English

### What this is

The LG V30 port of Windows on ARM has no working touchscreen. The panel's touch controller (STM FTM4, ACPI `STFT0400`) sits on I2C5 behind Qualcomm's BAM/qci2c stack, and several GPIOs gate its power and reset lines. This driver does all of that and then registers the panel with Windows as a proper digitizer.

Result on real hardware: Windows enumerates a `HID-compliant touch screen`, and finger contact is reported system-wide.

### Hardware facts it relies on

| Item | Value |
| --- | --- |
| Touch controller | STM FTM4 (ACPI id `STFT0400`), 10-point |
| I2C bus | I2C5 (`ACPI\QCOM001F\5`), 7-bit address `0x49`, 400 kHz |
| Power enables | GPIO 85 (`vdd`, 3.0 V), GPIO 86 (`vio`, 1.8 V) |
| Reset | GPIO 89 (active low) |
| Interrupt | GPIO 125 (not used by this driver — polling instead) |
| Sense / test pin | GPIO 91 (`ta_detect`) |
| Regulators | PMIC `LDO6_A` (1.8 V) + `LDO28_A` (3.0 V) voted via PEP0 |
| Panel resolution | 1440 x 2880 (HID logical max 1439 / 2879) |

### How it works

1. **Power and GPIO.** All pins come from ACPI (`GpioIo` / `GpioInt` resource descriptors) and are driven through the system GPIO stack via the Resource Hub (`IOCTL_GPIO_WRITE_PINS` / `IOCTL_GPIO_READ_PINS`). Direct MMIO of the TLMM block does **not** work in this port — reads come back as zero.
2. **Bring-up handshake.** Apply `vdd` then `vio`, release reset, send the FTS software reset (`B6 00 28 80`), wait ~130 ms, then poll register `0x85` until the controller answers with the ready event (`data[0] == 0x10`). Only then send `SENSEON` (`0x93`) and the interrupt-enable command (`B6 00 2C 48`).
3. **Polling.** A kernel thread polls `0x85` every ~6 ms (about 150 Hz, the panel's own frame rate) and decodes 8-byte events:

   ```
   EventID = data[0] & 0x0F      (3 = enter, 4 = leave, 5 = motion)
   TouchID = (data[0] >> 4) & 0x0F
   X = (data[1] << 4) | ((data[3] & 0xF0) >> 4)
   Y = (data[2] << 4) | (data[3] & 0x0F)
   Z = data[4]                   (pressure)
   ```
4. **HID reporting.** A 10-finger Windows digitizer report descriptor is handed to VHF (`VhfCreate` / `VhfStart`); each changed frame becomes one 64-byte input report (report ID 1: 10 x {Tip, Contact ID, X, Y}, then Scan Time and Contact Count). Report ID 2 is a feature report returning the contact count maximum.
5. **Diagnostics.** `IOCTL_TCH_GET_STATE` exposes a 156-byte state block (init step, error counters, last raw frame, decoded slots) plus a small debug snapshot, which is how the bring-up was debugged end to end.

### Critical installation gotcha (VHF)

`VhfCreate` returns `0xC0000010` (`STATUS_INVALID_DEVICE_REQUEST`) unless **the VHF driver sits below your driver in the device stack**. Two things are required, and both bit this project:

1. The INF must add the lower filter:

   ```ini
   [LGV30Tch_Install.NT.HW]
   AddReg = LGV30Tch_HW

   [LGV30Tch_HW]
   HKR,,"LowerFilters",0x00010000,"vhf"
   ```

2. `vhf.sys` must actually be present in `C:\Windows\System32\drivers`. Trimmed Windows-on-ARM phone images often keep the `vhf` service registered but leave the binary only in the component store; copy it out before installing:

   ```
   C:\Windows\WinSxS\arm64_dual_hidvhf.inf_*\vhf.sys  ->  C:\Windows\System32\drivers\vhf.sys
   ```

### Build

The driver is built in the cloud — no local WDK required:

- `.github/workflows/build.yml` runs on `windows-2022`, calls `./build.ps1`.
- `build.ps1` fetches the WDK + SDK headers/libs from NuGet, compiles `src/lgv30tch.c` with MSVC `cl.exe` for ARM64, links against `ntoskrnl`, KMDF and `VhfKm.lib`, signs the `.sys` with a freshly generated self-signed certificate, runs `Inf2Cat`, and publishes the `tch-driver` artifact containing `out/pkg/*` and `out/tch.cer`.

### Install (on the device)

```powershell
# test-signed driver must be allowed
bcdedit /set testsigning on
bcdedit /set nointegritychecks on

# trust the generated certificate
certutil -addstore Root        C:\Tools\TchDrv\tch.cer
certutil -addstore TrustedPublisher C:\Tools\TchDrv\tch.cer

# install / replace
pnputil /add-driver C:\Tools\TchDrv\lgv30tch.inf /install
Set-Service lgv30tch -StartupType Manual
Start-Service lgv30tch

# verify
Get-PnpDevice | Where-Object FriendlyName -match "touch"
```

The ACPI device must be present as `ACPI\STFT0400` with an I2C5 parent; the ACPI/DSDT side of that lives in [LGV30-WOA-ACPI](https://github.com/kuikoukou/LGV30-WOA-ACPI).

### Status and known limitations

- Working: power sequencing, controller init, event decoding, HID touch screen enumeration, system-wide touches.
- Polling, not interrupt driven — the INT line is sampled but not used for report timing.
- Multi-touch is implemented in the descriptor and parser, but only single-finger contact has been verified on hardware.
- Orientation follows the native portrait panel (X 0..1439, Y 0..2879); rotating the desktop may require swapping axes in `TchSubmitReport`.
- Backlight/brightness is a separate problem on this hardware (OLED panel driven over DSI `0x51` from the UEFI init sequence) and is not handled here.

### Credits

The VHF report descriptor and reporting structure follow the approach used by other Windows-on-ARM touch ports, in particular `MakrSas/topaz-woa` and `gahingwoo/woa-rockchip`. They saved a lot of trial and error.

---

## 中文

### 这是什么

LG V30（MSM8998，代号 *joan*）的 Windows on ARM 移植缺可用的触摸屏。这颗屏的触摸控制器是 **STM FTM4**（ACPI `STFT0400`），挂在 I2C5 上（走高通 BAM/qci2c），供电与复位由几个 GPIO 控制。本驱动把这些全做完，并把面板注册成 Windows 的标准数字化仪设备。

实机结果：设备管理器里出现 `HID-compliant touch screen`，手指触摸可被系统识别为真实触摸输入。

### 依赖的硬件事实

| 项目 | 值 |
| --- | --- |
| 触摸控制器 | STM FTM4（ACPI id `STFT0400`），10 点 |
| I2C 总线 | I2C5（`ACPI\QCOM001F\5`），7 位地址 `0x49`，400 kHz |
| 供电使能 | GPIO 85（`vdd`，3.0 V）、GPIO 86（`vio`，1.8 V） |
| 复位 | GPIO 89（低有效） |
| 中断 | GPIO 125（本驱动不用中断，改为轮询） |
| 检测脚 | GPIO 91（`ta_detect`） |
| 稳压器 | PMIC `LDO6_A`（1.8 V）+ `LDO28_A`（3.0 V），经 PEP0 投票 |
| 面板分辨率 | 1440 x 2880（HID 逻辑最大值 1439 / 2879） |

### 工作原理

1. **供电与 GPIO。** 所有引脚都来自 ACPI 资源描述符（`GpioIo` / `GpioInt`），通过系统 GPIO 栈（Resource Hub 的 `IOCTL_GPIO_WRITE_PINS` / `IOCTL_GPIO_READ_PINS`）操作。在这个移植上直接映射 TLMM 寄存器读回全 0，走不通。
2. **上电握手。** 先拉高 `vdd` 再拉高 `vio`，释放复位，发 FTS 软复位（`B6 00 28 80`），等约 130 ms，然后反复读寄存器 `0x85` 直到收到就绪事件（`data[0] == 0x10`）。只有就绪后才发 `SENSEON`（`0x93`）和中断使能（`B6 00 2C 48`）。
3. **轮询。** 内核线程每约 6 ms 读一次 `0x85`（≈150 Hz，接近面板自身帧率），按 8 字节事件解析：

   ```
   事件类型 = data[0] & 0x0F      (3 = 按下, 4 = 抬起, 5 = 移动)
   触点 ID  = (data[0] >> 4) & 0x0F
   X = (data[1] << 4) | ((data[3] & 0xF0) >> 4)
   Y = (data[2] << 4) | (data[3] & 0x0F)
   Z = data[4]                   (压力)
   ```
4. **HID 上报。** 把一份 10 指的 Windows 数字化仪报告描述符交给 VHF（`VhfCreate` / `VhfStart`）；每次坐标变化生成一个 64 字节输入报告（报告 ID 1：10 组 {Tip、Contact ID、X、Y}，后跟 Scan Time 与 Contact Count）。报告 ID 2 是特性报告，返回最大触点数。
5. **诊断。** `IOCTL_TCH_GET_STATE` 返回 156 字节状态块（初始化步骤、各种错误计数、最近一帧原始数据、解析后的触点）以及一小段调试快照，整个调试过程就靠它。

### 安装的两个关键坑（VHF）

只要 **VHF 驱动不在你的驱动下方**，`VhfCreate` 就返回 `0xC0000010`（`STATUS_INVALID_DEVICE_REQUEST`）。本项目这两个坑都踩过：

1. INF 必须把 `vhf` 注册为下层筛选器：

   ```ini
   [LGV30Tch_Install.NT.HW]
   AddReg = LGV30Tch_HW

   [LGV30Tch_HW]
   HKR,,"LowerFilters",0x00010000,"vhf"
   ```

2. `vhf.sys` 必须真的在 `C:\Windows\System32\drivers` 里。精简过的 Win-on-ARM 手机镜像经常只保留了 `vhf` 服务注册，文件却只在组件库里，安装前先拷出来：

   ```
   C:\Windows\WinSxS\arm64_dual_hidvhf.inf_*\vhf.sys  ->  C:\Windows\System32\drivers\vhf.sys
   ```

### 编译

无需本地 WDK，全部云编译：

- `.github/workflows/build.yml` 跑在 `windows-2022` 上，执行 `./build.ps1`。
- `build.ps1` 用 NuGet 拉 WDK + SDK 头文件与库，用 MSVC `cl.exe` 交叉编译 `src/lgv30tch.c`（ARM64），链接 `ntoskrnl`、KMDF 与 `VhfKm.lib`，用临时生成的自签名证书签 `.sys`，跑 `Inf2Cat`，最后发布 `tch-driver` 产物（含 `out/pkg/*` 与 `out/tch.cer`）。

### 安装（在设备上）

```powershell
# 允许测试签名驱动
bcdedit /set testsigning on
bcdedit /set nointegritychecks on

# 信任生成的证书
certutil -addstore Root        C:\Tools\TchDrv\tch.cer
certutil -addstore TrustedPublisher C:\Tools\TchDrv\tch.cer

# 安装 / 替换
pnputil /add-driver C:\Tools\TchDrv\lgv30tch.inf /install
Set-Service lgv30tch -StartupType Manual
Start-Service lgv30tch

# 验证
Get-PnpDevice | Where-Object FriendlyName -match "touch"
```

ACPI 侧必须已经存在 `ACPI\STFT0400` 设备（父设备为 I2C5），DSDT/UEFI 部分在 [LGV30-WOA-ACPI](https://github.com/kuikoukou/LGV30-WOA-ACPI)。

### 现状与已知限制

- 已可用：上电时序、控制器初始化、事件解析、HID 触摸屏枚举、系统级触摸输入。
- 采用轮询而非中断：INT 脚只做电平观察，不参与上报节拍。
- 多点触摸在描述符和解析里都实现了，但实机只验证过单指。
- 方向按原生竖屏（X 0..1439，Y 0..2879）；如果要横屏使用，需在 `TchSubmitReport` 里交换轴。
- 亮度是这台机器的另一个独立问题（OLED 面板只能在 UEFI 初始化序列里用 DSI `0x51` 固定），不在本仓库范围内。

### 致谢

VHF 报告描述符与上报结构参考了其它 Win-on-ARM 触摸移植的做法，尤其是 `MakrSas/topaz-woa` 与 `gahingwoo/woa-rockchip`，省了大量试错。

---

## Repository layout

```
build.ps1                  cloud build: WDK from NuGet -> ARM64 .sys -> sign -> Inf2Cat
lgv30tch.inf               device INF (ACPI\STFT0400, adds vhf as LowerFilters)
src/lgv30tch.c             the whole driver: GPIO power, FTS init, polling, VHF HID reports
.github/workflows/build.yml GitHub Actions: windows-2022 + build.ps1, artifact tch-driver
```

## License

No license file yet — treat it as source you can learn from; open an issue if you want a specific license applied.
