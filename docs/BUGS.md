# 已知问题归档（2026-11-29）

> 镜像基线：固化在 recovery 的 boot-round9-0296-0297.img（内核含补丁 0001–0303，其中 0298–0303 默认关闭）。
> 正常开机进 Android，**电源 + 音量上**进 iOS。

## 1. 已修复（有实机验证）

| 问题 | 修复 | 证据 |
|---|---|---|
| 锁屏后卡死、进不去桌面（看似触控失灵） | 0296：丢帧路径推进 fSwapDone/fSwapScanID，SwapWait 不再永久悬空 | 连续锁屏/解锁 3–5 次均正常；swap_wait_timeouts 从 4902（40/s 增长）降到 ~0.6/s |
| SSH 用一会儿就断且不自愈 | 0297：内核线程看门狗，地址被删 2 秒内补回 | 手动 ifconfig ue0 192.168.7.2 -alias 后 6 秒恢复 |
| 桌面/应用滑动撕裂、移动黑块 | sweetfb_swapdepth=1（boot-arg） | 用户确认桌面与应用内撕裂消失 |

## 2. 已知未修复

| 编号 | 问题 | 现状与证据 | 下一步 |
|---|---|---|---|
| B1 | 亮屏瞬间、滑动解锁后各有短促撕裂 | 只在这两个时刻出现；桌面/应用稳定后干净。0302（限速 45 Hz）反而让桌面撕裂回归；0303（flush 对齐帧边界）无变化 | 需要能分辨那几帧是内容不全还是链路未同步；长期解见 B2 |
| B2 | 60 Hz 无余量 | 0301 实测 DSI 占空比：静止 81%、滑动 100%；一帧 10.11 MB 需 ~13.5 ms ≈ 1.5 Gbps/lane。Android 同面板 panel-clockrate=1100000000（2.2 Gbps/lane）、无 DSC | 把 DSI PHY PLL 提到 1.1 GHz（改 UEFI 或内核 PHY 编程） |
| B3 | 音量调不了 | 仓库内没有任何音频驱动（无编解码器/总线补丁），iOS 没有输出设备 | 属音频栈缺失的独立大工程；不是音量键或 HUD 的问题（键事件已送达：key=1→0xe9、key=2→0xea） |
| B4 | 音量 HUD 为纯黑条；音量上不出现 | HUD 是合成器材质层；上键无变化疑似已在最大音量 | 与 B1/B2 可能同源，待显示链路有余量后复验 |
| B5 | 音量 HUD 出现在屏幕左侧 | 设备身份报成 iPhone11,8 (XR)，XR 音量键在左；本机实体键在右 | 外观问题，非渲染 bug |
| B6 | Wi-Fi 未在 Settings 中可用 | 固件已在根卷、sweet_wifi_step=255、wifi_lx=2 wifi_scan=1 实测扫到 14 个网络；后续提交加了 wifi_iokit=1 的 IO80211Interface 发布 | 见 §3 |
| B7 | 音频/蓝牙/蜂窝/相机/传感器不工作 | 从 iOS 16 路线延续的已知缺口 | 各自独立 |

## 3. Wi-Fi 现状（下一步要动的地方）

两份文档不一致，以代码与实测为准：

- docs/WIFI-PORT-IOS18.md 停在 Stage C 的 RMTFS 池问题（已过时：代码现在用 0-rmtfs-ram 文件做池）。
- docs/DUALBOOT-STATUS-20261119.md 记录：固件已入根卷、step=255、扫到 14 个网络，卡点是 wifid 需要
  IOKit 里的 IO80211Interface 才承认有 Wi-Fi。
- 但 git 记录显示该卡点已被处理：7361b24（publish a gated IO80211Interface, wifi_iokit=1）、
  c40ed66 / 2f3e286（en0 link-up 通告）、2536ce9（WPA3 SAE）。

因此下一次验证**不需要重新构建**，只需带参数引导：

    ...原有显示参数... wifi=1 wifi_lx=2 wifi_iokit=1 wifi_bdf=bd_f11cn.bin wifi_scan=1

判据：kern.sweet_wifi_step（255 = 走到位、100+N = 第 N 步失败）、日志里的 THE SCAN HEARD N NETWORKS、
以及设置里 Wi-Fi 面板是否变可用。

## 4. 环境坑（会浪费时间的）

- USB CDC-ECM 链路会整体失效：Windows 侧 usbipd attach 报 Failed to attach，重新 attach 无效，
  需要**物理拔插 USB 线**才能恢复。
- WSL 需要常驻会话，否则 usbipd attach 报无发行版。
- 网卡名在 usb0 与 enx02005e77ee01 之间变化，写死名字的脚本会失效；用 tools/raphael/usblink.sh up。
- 设备上没有 killall/PlistBuddy/plutil/notifyutil；有 /var/jb/usr/bin/{kill,launchctl,od,sleep}。

## 13. Wi-Fi 进展（2026-11-29 夜）

### 13.1 从「完全不动」到「射频栈全通」

| 阶段 | 现象 | 处置 |
|---|---|---|
| 初始 | `kern.sweet_wifi_step=0`、无任何 `wifi:` 日志 | 原因一：`/usr/local/share/firmware/wifi` 不存在（固件被根卷重建冲掉） |
| 补固件后 | `step=115`、`lookups=41` | 30 个 modem 段全部读入 |
| 加探针 | `kern.sweet_wifi_init_entered=1` | 证明 init 被调用，卡在固件读取 |

### 13.2 射频链路实证（日志原文）

```
wifi: 7: mailbox magic (0xc300000) = 0x4d41494c          <- APCS 邮箱已开
wifi: 8: TRUSTZONE ACCEPTS THE WI-FI DSP'S SIGNATURE       <- TrustZone 验签通过
wifi: 8: TrustZone takes the place: 0x9600000 bytes at 0x8e000000
wifi: 9: ... 31 段写入并逐字读回
wifi: 11: THE WI-FI DSP SAYS IT IS UP ... 49.698 ms after TrustZone started it
wifi: glink: THE CHANNEL "IPCRTR" IS OPEN both ways
wifi: 14: QRTR ... services it has told of: 45; the Wi-Fi firmware's service: THERE
wifi: TFTP ... RMTFS ... 6144 sectors read, 0 written
```

即 **MPSS/DSP/SMP2P/GLINK/QRTR/RMTFS/TFTP 全部工作**，卡的只是最后驱动取固件。

### 13.3 当前唯一剩余失败点

```
lx: the driver asks for the file "ath10k/WCN3990/hw1.0/firmware-5.bin": there
invalid firmware magic
could not probe fw (-2)  ->  wifi: THE RADIO DID NOT COME UP: step 15 failed
```

两层原因，均已处理：

1. **路径被拒**（0305）：`hakios_image_file()` 只接受 `dir == "fw"`，驱动的子目录请求全被拒。
   已改为接受任意子目录并按 `<dir>/<name>` 读 `wifi/` 下（`hakios.wifi_shim.c`）。
2. **固件内容非法**：原 `firmware-5.bin` 是手工占位，报 `invalid firmware magic`。
   已改为 ath10k 的 TLV 结构：`IE_VERSION(1)` + `IE_FEATURES(2)` + `IE_TIMESTAMP(3)`，
   尾部 u32 `0x4d3a13`（`ATH10K_FW_TLV_MAGIC`），28 字节；`firmware-2..6.bin` 与裸名 `firmware-5.bin`
   两处路径都替换为同一份合法内容，并附带 `bd_f11cn.bin` 作板数据。

**待验证**：重启后 `invalid firmware magic` 是否消失、`en0` 是否出现、`kern.sweet_wifi_step` 是否到 255。

### 13.4 复现命令（本机）

```sh
# 1) 生成合法 firmware-5（TLV）
python .work/mkfw5d.py backups/wifi-fw/firmware-5.bin
# 2) 按驱动路径铺开并推送
python .work/stage-fw2.py backups/wifi-fw .work/fwstage2
wsl.exe -d Ubuntu-22.04 -u root sh -lc "cd /mnt/d/Desktop/codex/k20pro && tar -C .work/fwstage2 -cf - . | \
  ssh -i ~/.ssh/raphael_ios_ed25519 root@192.168.7.2 'cd /usr/local/share/firmware/wifi && tar -xf -'"
# 3) 用带 wifi=1 的镜像引导
fastboot boot backups/boot-round22-wifi305loud.img
```

