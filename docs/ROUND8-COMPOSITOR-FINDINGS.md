# Round 8：黑块/撕裂根因否证——问题在 Metal 合成器，不在显示路径

日期：2026-11-29。设备：Redmi K20 Pro (raphael)，镜像 `backups/boot-round7-0295.img`
（0295 内核，`fastboot boot` 临时引导，未写任何分区）。

## 0. 一句话结论

**黑块与"随内容移动的撕裂"是 Chlorophyll 的 Metal 合成器写进画面的，不是 framebuffer /
scanout / DSI 路径产生的。** 把 `backboardd` 切回原生（CPU）合成器后，黑块完全消失；
换回 Metal 后复现。过去 7 轮针对 `scanoutPresent()` / swapsync / latch 的修补不可能修好它。

## 1. 决定性 A/B（本轮新证据）

切换手段是仓库自带的运行期开关，不需要重新构建内核：

```sh
# 切到原生 CPU 合成器
touch /private/var/tmp/bgmtl-bb.off
/var/jb/usr/bin/kill -9 <backboardd pid>        # 注：设备上没有 killall/PlistBuddy/plutil
```

`/private/var/tmp/bgmtl-env.log` 原文：

```
bgmtl-env: pid 60  /usr/libexec/backboardd: BGMTL_BB=1 (Metal)      <- 切换前
bgmtl-env: pid 382 /usr/libexec/backboardd: stock (bgmtl-bb.off present)  <- 切换后
bgmtl-env: pid 453 /usr/libexec/backboardd: BGMTL_BB=1 (Metal)      <- 删掉 bb.off 后再切回
```

用户在同一台机器、同一镜像上的实机观察：

| 合成器 | 黑块 | 音量条 |
|---|---|---|
| Metal (BGMTL_BB=1) | 滑动时出现 | 按音量−：纯黑竖条 |
| 原生 CPU (stock) | **完全消失** | 完全不出现 |

配合用户补充的"静止状态没有黑块/撕裂，一滑动就出现"，说明黑块是**逐帧写进合成结果**的，
而不是面板静态缺陷、也不是显示端读到了旧帧。

历史证据同向：`docs/HANDOVER-GPU-SCANOUT.md` §7 记录的 `sweetfb_scanout=0`（纯 CPU 拷贝）
下黑块依旧——那时合成器仍是 Metal。两条独立路径都指向合成器输出本身。

## 2. 本轮排除的其它假设

| 假设 | 做法 | 结果 |
|---|---|---|
| 半透明/毛玻璃材质(backdrop blur)坏掉 → 黑 | 设置 → 辅助功能 → 显示与文字大小 → 降低透明度 = 开 | **无效**，黑块仍在；音量条依旧只有"概率出现纯黑条" |
| 多图层走无 alpha 混合的拷贝路径 | 统计 `kern.sweet_fb` 的 `scanout_declines` / `copy_frames` | **否定**：800 帧窗口内 `scanout_declines=0`、`copy_frames=1`，全部单层整画布直扫 |
| 音量上键没被驱动识别 | 抓 `SWEET KEYS` / `SWEET HID` 内核日志 | **否定**：两键都送达 —— `key=1 → 0xe9 (VolumeIncrement)`，`key=2 → 0xea (VolumeDecrement)` |
| GPU 还没画完就把帧交给面板 | `0281` 在 `scanoutPresent()` 提交前排空 GPU fence | **无效且空转**：`scanout_us_max ≈ 624 µs`，fence 每次都立即通过，说明它看不到合成器这一帧的写入 |

**关于音量条的"左侧/右侧"**：不是渲染镜像错误。移植把设备身份报成 iPhone11,8 (D22 / XR)，
而 XR 的音量键在**左侧**；K20 Pro 的实体音量键在右侧。这是身份信息与硬件不一致导致的，
属外观问题，与黑块无关。

**关于"音量上完全不出现"**：HID 事件确实送达。优先怀疑音量已在上限/系统无音频路由导致
数值不变而不弹 HUD，而不是输入驱动丢键。

## 3. 为什么会这样（当前判断，未完全证实）

Metal 合成器每帧把内容渲染进 CA 交出的 IOSurface；我们只是把这张 surface 交给面板。
若合成器在**尚未写完**时就被上屏，未画到的区域即是黑块，接缝随扫描下移——这与"只在滑动时出现"、
"黑块随内容移动"完全吻合。`0281` 的 fence 语义不足以覆盖合成器的写入（见上表最后一行）。

要最终区分「竞态（帧没画完就上屏）」与「合成器自身写黑（分块/解析错误）」，
需要在黑块出现时抓 `kern.sweet_fb_shot`（面板实际扫描的那一帧）逐像素看：
黑区若是半绘制状态 → 竞态；若是整齐的 tile 对齐方块 → GMEM 分块/解析错误。

## 4. 下一步（按代价排序）

1. **给 backboardd 加 freedreno 调试开关**（不需要重新构建内核）：
   `/var/jb/usr/bin/launchctl setenv FD_MESA_DEBUG sysmem` 后重启 backboardd。
   `sysmem` 绕过 GMEM 分块渲染；若黑块消失，即证明是分块/解析路径的问题。
   可依次试 `sysmem` / `nobin` / `inorder`。
2. **抓帧取证**：`sysctl -b kern.sweet_fb_shot`（375x812 BGRA，16 字节头 `SHOT`+w+h+bpr），
   解码见 `.work/shot2png.py`。需要在滑动/音量条出现的瞬间连拍。
3. 若确认是合成器 bug：修 Chlorophyll（`libbgair.dylib` / `bgmtl-inject.dylib`，
   上游预编译件），或在 root 镜像里换一版。
4. 临时可用性兜底：`bgmtl-bb.off` 走 CPU 合成器（画面正确，但约 10 fps）。

## 5. 本轮踩到的操作坑（会浪费下一个人同样的时间）

- 设备上**没有** `killall`、`PlistBuddy`、`plutil`、`notifyutil`、`defaults`；
  有 `/var/jb/usr/bin/kill`、`/var/jb/usr/bin/launchctl`、`/var/jb/usr/bin/od`。
- **USB CDC-ECM 链路随息屏断开，亮屏后不会自己恢复**，必须重新引导（`fastboot boot`）。
  因此每次 SSH 会话窗口很短：先做完所有事，再让用户看效果。
- `usbipd attach` 需要有一个 WSL 发行版在跑；重新 attach 后要重跑
  `tools/raphael/usblink.sh up` 配 192.168.7.1/24。
- 一次 SSH 里连抓 90 帧会跑满 40 秒以上，超时断链即全部丢失；应改为设备端循环写入
  `/private/var/tmp` 后一次性 tar 拉回（脚本：`.work/burst.sh`）。

## 6. 2026-11-29 追加：backboardd 重启会丢触控

在本轮实验里对 `backboardd` 做过多次 `kill -9`（launchd 会重新拉起）：

- 前两次（切 CPU 合成器、切回 Metal）之后触控仍可用；
- 在 `launchctl setenv FD_MESA_DEBUG sysmem` 之后的那次重启，用户报告**触控完全失效**；
- 随后 `launchctl unsetenv FD_MESA_DEBUG` + 再重启一次，未能当场确认恢复（USB 链路已断）。

**结论（操作层面）**：`kill -9 backboardd` 不是安全的调试手段——HID/触控服务在重启后
可能不再重新接上，且只能靠整机重启恢复。以后要改合成器行为，优先"改完再整机重启"，
不要在用户正要用机器时反复杀 backboardd。

**FD_MESA_DEBUG 实验状态**：`launchctl setenv FD_MESA_DEBUG sysmem` 返回 0，
但效果未获评估（触控先挂掉，无法验证）。该实验仍值得做，但应改为**整机重启前**设置好，
或在 `/System/Library/LaunchDaemons/com.apple.backboardd.plist` 的 EnvironmentVariables 里固化。

**恢复手段**：长按电源 / 重启进 fastboot，重新 `fastboot boot` 即回到干净状态（触控恢复）。


> **更正（同日）**：触控在数分钟后**自行恢复**，未重启。因此上一节「kill -9 backboardd 会丢触控」
> 的判断不成立——那是 HID 重连的短暂窗口，不是持久损坏。kill -9 backboardd 可继续用于调试，
> 但每次重启后要留出约 30 秒让 HID 重新接上再让用户操作。


## 7. 2026-11-29 追加：scanout=0 把黑块大幅压下去（关键新证据）

用 `tools/raphael/mkboot-raphael.sh` 在本机重新打包（只改 boot-args，内核同一个），
镜像 `backups/boot-round8-noscanout.img`（`sweetfb_scanout=0`，其余参数与 Round 7 一字不差，
sha256 `6ffca01e...2c21c1`），`fastboot boot` 后用户实测：

> 撕裂和黑条**明显少了**，但**还有**；同时**不如之前跟手**。

即：直扫放大了伪影（面板在 GPU 仍在写那块 surface 时直接读它），CPU 拷贝把它们压下去大半，
但拷贝本身仍会读到一个「可能还在写」的源帧，所以残余仍在；代价是每帧 10 MB memcpy 导致掉帧感。

### 代码里已有的正解（尚未启用）

`SweetFramebuffer.cpp` 已实现 scan-out copy（0235/0240/0241），boot-arg `sweetfb_scancopy`：

- `=1`：每帧拷进 3 个帧缓冲自有 buffer，面板扫这些 buffer（`fScanPanel`/`fScanQueued` 保证不写正在显示的）；
- `=2`：**用 GPU 2D 引擎做这次拷贝**。注释给出的关键论证：blit 排队在该帧自身绘制之后，
  「anything CoreAnimation submits later runs after it on the GPU ring, so its surface is read before it can be drawn again」
  —— 这正是「既拿到完整帧、又不用 CPU 搬 10 MB」的方案。

**但它目前开不起来**：`fScanCopy = fEarly && sc != 0`，而 `fEarly` 在 raphael 只有
`sweetfb_scanout=1` 才能建立（`sweetfb_direct=1` 需要 SMMU bypass，raphael 是 TRANSLATE，永远不成立）；
而 `sweetfb_scanout=1` 又会让 `zcPresent()` 里的 `scanoutPresent()` 抢先吃掉这一帧
（`SweetFramebuffer.cpp:2817` 的 `if (text == NULL && fScanout)` 在 `:2876` 的 scancopy 分支之前）。

结论：若要试 GPU-blit 拷贝，需要一个最小补丁让 `fScanCopy` 优先于直扫，例如把
`if (text == NULL && fScanout)` 改成 `if (text == NULL && fScanout && !fScanCopy)`，
然后用 `sweetfb_scanout=1 sweetfb_scancopy=2` 引导，看 `kern.sweet_fb` 的
`scan_gpu=`（1 生效 / 2 退避）与 `scan_gpu_copies` 是否增长。

> 风险：raphael 的 low pool 可能不存在（stats 里长期是 `pool_total=0`），
> `sweet_lowpool_window()`/`sweet_gpu_blit_window()` 若失败会置 `fScanGpuOff`，
> 自动退回 CPU 拷贝（即等效 scanout=0 的表现），不会比现在更糟。


## 8. 已确认的修复：sweetfb_swapdepth=1（2026-11-29 实机验证）

### 8.1 结论

把 swap 深度从默认 2 改成 1，**撕裂与黑块完全消失**，这是本机型 8 轮以来第一个被用户确认的视觉修复。

| 镜像 | swapdepth | latepresent | latchguard | 用户实测 |
|---|---|---|---|---|
| `boot-round7-0295.img`（原） | 2（默认） | 1 | 8000 | 撕裂 + 黑块 |
| `boot-round8-noscanout.img` | —（scanout=0） | 1 | 8000 | 明显减少但仍有，不跟手 |
| `boot-round8-depth1.img` | **1** | 1 | 8000 | **无撕裂黑块**，但不跟手 |
| `boot-round8-depth1-fast.img` | **1** | 0 | 0 | **无撕裂黑块 + 更跟手**（当前最佳） |

可用镜像：`backups/boot-round8-depth1-fast.img`（53,846,016 B，sha256 `68a54172...546a1e8a`）。
内核与 Round 7 完全相同（`backups/kernel-round7/kernel.development.sweet`），**只是 boot-args 不同**，
所以本修复不需要重新编译。

### 8.2 为什么（代码依据）

`SweetFramebuffer.cpp` 里 `swapReady()` 的语义：

- depth 2（默认）：`SwapWait(N)` 在 **N-1 已 latch** 时就回答完成；
- depth 1：`SwapWait(N)` 必须等到 **N 自己 latch**。

而 0235 的注释把 depth 2 的后果写得很直白：

> 「answering earlier (swapdepth 2) lets it draw into the surface on the panel (tearing)」

即 depth 2 下 CoreAnimation 会立刻在**面板正在扫描的那块 surface** 上画下一帧，
未画到的区域就是移动的黑块，扫描线位置就是接缝。depth 1 用一个在途帧的代价消除了它。

### 8.3 代价与后续

depth 1 每帧多等一次 latch（实测 `swap_wait_us` 约 9 ms），因此帧率上不去；
关掉 `latepresent` / `latchguard`（它们在 depth 1 下只增加延迟）后跟手度已明显改善。

**要真正拿到稳定 60 Hz，必须让 depth 2 变安全**，也就是让 CoreAnimation 不去碰正在显示的那块 surface。
代码注释认为负责这件事的是 in-use hold（`sweet_hold()`，写 IOSurface 共享状态页 +0x18，
该偏移来自 0099 的 iOS 16.7 结论）。而实测 depth 2 会撕裂，说明 **这个 hold 在 iOS 18 上大概率没生效**：
唯一真正拦住 CA 的是 `SwapWait` 的阻塞。

下一步（按优先级）：
1. 从 iOS 18 的 IOSurface.framework / dyld 共享缓存里确认 in-use 计数的真实偏移与宽度，修正 `sweet_hold()`；
2. 或改为在 latch 之后再延迟一帧才释放 hold（用 `sweetfb_latchguard` 试探到 16000 µs 之类），
   但这只影响 release 时机，救不了 CA 提前取 buffer 的问题；
3. 若两者都不可行，depth 1 即是该平台的正确工程折中。


## 9. 锁屏后卡死进不去桌面（2026-11-29 定位，补丁 0296）

### 9.1 现象

解锁一次、再锁屏之后，机器停在锁屏界面，触控、滑动都没反应，看着像「触控坏了」。

### 9.2 实测数据（卡死当时，SSH 读取）

```
swaps=856          swaps_s=0.00        <- 不再产生新帧
swap_waits=6213    -> 6412 (+199 / 5 s)
swap_wait_timeouts=5543 -> 5742 (+199)  <- 每一次等待都超时
swap_wait_us=25125  <- 等于 1.5 帧上限 25 ms，说明每次都跑满超时
scanout_frames=837  scanout_latched=837 <- 已提交的帧全部正常上屏
gpu_drops=14                             <- GPU gate 丢帧发生过
SpringBoard 27 Ss / backboardd 59 Rs（存活，CPU 很低）
```

`kern.sweet_fb_trace` 尾部：

```
854 swap 87785316 scan 87786101 latch 87791469 done 87791469 wcall 87785769 wret 87791699
855 swap 87872036 scan 0 latch 0 done 0 wcall 87872036 wret 0     <- 提交了，从未被扫描，SwapWait 从未成功
856 swap 87953101 scan 0 latch 0 done 0 wcall 0 wret 0
```

即：有一个线程以 25 ms 一次、约 40 次/秒的节奏反复等 swap 855，永不成功，于是再也不出帧 ——
画面停住，触摸自然“没反应”。**不是触控驱动的问题**（此前多次误判为触控失效）。

### 9.3 根因

`gpuGateOpen()` 在 GPU 50 ms 内没完成本帧写入时返回 2，`swapFired()` 走 0279 的丢帧分支：

```c
if (gate == 2) {
        /* 0279: drop it rather than show a half-drawn frame; the panel keeps the last complete one. */
        fb->fDirty = false;
        ...release holds...;
        return;
}
```

它只清 `fDirty` 并释放 hold，**没有推进 `fSwapDone` / `fSwapScanID`**。而这两个计数只在真正扫描一帧时才前进
（`zcPoll()`），于是 `swapReady(855)` 永远为假：`SwapWait(855)` 永远超时 Busy，CoreAnimation 无限重试，
渲染线程停摆。depth 1 / depth 2 都会中招（depth 2 还多一个 `scan == id` 的条件）。

### 9.4 修复（0296）

丢帧分支在释放 hold 之前，把 `fSwapDone` / `fSwapScanID` / `fSwapPrevScan` 推进到被丢弃的那个 swap id，
并补一条 trace 的 `done` 时间。面板仍然保持上一帧完整画面（丢帧的本意不变），但 swap 对 CA 而言已完成。

```
commit 70653ea  fb: complete a dropped scan-out swap so SwapWait cannot stall the compositor (0296)
CI run 46236590589
```

### 9.5 复验判据

新内核引导后，锁屏/解锁若干次，再读：

- `swap_wait_timeouts` 不应再以每秒 ~40 的速率增长；
- `swaps` 在界面有交互时应持续增长；
- 若仍卡死，`kern.sweet_fb_trace` 中最新 id 的 `scan` 是否非 0。


## 10. 0296 / 0297 实机验证（2026-11-29 晚）

镜像 `backups/boot-round9-0296-0297.img`（`kernel-round9`，CI run `46238161909`，`errors.txt` 0 B，
内核 20,005,512 B），引导后实测：

### 10.1 0296：锁屏不再卡死

用户连续锁屏/解锁 3~5 次：**每次都进得去桌面**。同一轮里 `kern.sweet_fb`：

```
swaps=3469  scanout_frames=3374  scanout_latched=3374   （帧流持续，没有停摆）
swap_wait_timeouts=97    （旧版卡死时是 4902，且以 ~40/s 增长；现在 ~0.6/s）
gpu_drops=83             （丢帧仍在发生，但每帧都正常收尾，不再拖死 SwapWait）
gpu_hold_timeouts=83     （GPU gate 仍在超时——fence 看不到合成器这一帧的写入，见 §8.3）
```

### 10.2 0297：USB 地址被删自动恢复

在设备上主动执行 `/sbin/ifconfig ue0 192.168.7.2 -alias` 删掉地址，6 秒后：

```
ping 192.168.7.2  ->  2 packets transmitted, 2 received, 0% packet loss
ssh              ->  SSH_BACK
/sbin/ifconfig ue0 ->  inet 192.168.7.2 netmask 0xffffff00 broadcast 192.168.7.255
```

即看门狗在 2 秒的轮询周期内把地址补了回来。此前「SSH 用一会儿就断、且不会自己恢复」
正是这个地址被删后没人补；现在链路会自愈，不必再重启整机。

### 10.3 仍然存在的问题

- **锁屏界面仍有撕裂/黑块，解锁进桌面后消失**。桌面路径已被 depth=1 修好，锁屏是另一条路径
  （锁屏是整屏壁纸 + 时钟，GPU 在持续出帧）。结合 `gpu_hold_timeouts=83`，「GPU gate 超时就丢帧」
  在锁屏这种连续出帧场景下触发得最多，丢的帧就是肉眼看到的缺口。下一步应解决 fence 的可见性
  （见 §8.3），那样 depth 2 + 全速也能安全。
- 音量条的「纯黑」尚未在新内核上复验。


## 11. 过渡期撕裂：0298 否证与 0299（ring 位置门控）

### 11.1 现象与测量

用户描述：撕裂只在**动态加载**时出现（锁屏亮屏、上滑解锁、进桌面那几下、首次开 App），
完全静止时没有；进入桌面稳定后其余界面也没有。

一次「锁屏 → 解锁」的 0.6 s 采样（固化版 round9）：

```
scanout_declines = 0        <- 全程没有任何一帧退回多图层/拷贝路径
gpu_drops        57 -> 95   <- 与 gpu_hold_timeouts 同步增长
swap_wait_timeouts 68 -> 116
```

即过渡期的异常**全部**来自 `gpuGateOpen()` 判定「GPU 还没画完」，而它同时决定丢帧。

### 11.2 0298：缩短等待无效

`0298` 把 gate 的等待上限从 50 ms（3 帧）收到 1.25 帧，用户实测：**撕裂与卡顿都无变化**。
结论：问题不是「等太久」，而是丢帧判定本身建立在不可靠的信息上——`fPendFence` 只是换帧瞬间的
seqno 快照，覆盖不到合成器为这一帧提交的、或仍在队列里没被执行的工作。

### 11.3 0299：用 CP ring 位置判定

`sweet_a630.c` 里本来就有可靠判据 `gpu_cp_idle_now()`：

```c
return gpu_r(A6XX_CP_RB_RPTR) == ring_wptr && sweet_gpu_fence_done(a630_dev.seqno);
```

它同时看 ring 读指针和 GPU 写回的 fence。直接用它做门控会太严（合成器往往已经把下一帧的
命令排进 ring，等「完全空闲」等于等一帧）。所以改成**快照式**：

- `swap()` 时记录 `fPendRing = sweet_gpu_ring_pos()`（当时的 ring 写位置，dword 下标）；
- 上屏前要求 `sweet_gpu_ring_passed(fPendRing)`，即 `RPTR` 已追上该位置（用有符号差，天然处理回绕）；
- 同时仍要求原来的 fence 通过。

这样只等「截至本帧提交的工作被 GPU 读完」，不等之后排进来的工作，既不会串行化也不会漏掉本帧。

**保险阀**：若 ring gate 连续 2 秒不放行（例如 GPU 挂起导致 RPTR 不动），本次启动内自动关闭该门控并
打一行 `SWEET FB: ring gate off for this boot`，回退到 0298 的行为，不会把界面冻死。

验证镜像：`backups/boot-round11-0299.img`（CI run 见提交记录）。判据：

- 过渡期撕裂是否消失；
- `kern.sweet_fb` 的 `gpu_drops` 是否还在涨（涨=仍在丢帧，只是不再撕裂）；
- 日志里是否出现 `ring gate off`（出现=保险阀触发，说明 GPU 长时间没读 ring）。


### 11.4 0299 否证：RPTR 不是「执行完成」

`0299` 改用 CP ring 写位置做门控（等 `RPTR` 追上换帧时的位置）。用户实测：**无变化**。

原因清楚了：**CP 的 RPTR 表示「命令已被解析」，不是「像素已画完」**——CP 远跑在 3D 流水线前面。
所以门控条件永远瞬间满足，等于没加。这条记录留作后续别再走这个方向。

### 11.5 0300：fence 写回的时机错了（真正的原因）

`sweet_gpu_submit()` 的收尾顺序是：

```c
if (a630_stamps) {
        ring_emit(pkt7(CP_WAIT_FOR_IDLE, 0));   /* the end stamp is the pipeline's, not the CP's (it runs ahead) */
        ring_time(a630_dev.seqno, 1);
}
ring_emit(pkt7(CP_EVENT_WRITE, 4));
ring_emit(CACHE_FLUSH_TS | CP_EVENT_WRITE_IRQ);   <- 这就是 kernel/userland 的 fence
ring_emit(SCRATCH_VA + SCRATCH_FENCE);
ring_emit(a630_dev.seqno);
```

原来的注释已经写明「the CP runs ahead」——但 `CP_WAIT_FOR_IDLE` 只在打点模式才发。于是
`CACHE_FLUSH_TS` 是在 CP **解析到**该包时就被执行、写回 `SCRATCH_FENCE`，此时 3D 流水线可能还在画。
这正好解释 `0281` 的实测：`scanout_us_max ≈ 624 µs`，fence 从来不等待。

`0300` 把 `CP_WAIT_FOR_IDLE` 移到无条件路径（fence 包之前），fence 才真正代表「这一帧画完了」。
配合 `0298` 的 1.25 帧门控上限：画完的上屏、没画完的丢弃，而不是把半成品推给面板。

验证镜像：`backups/boot-round12-0300.img`。判据：

- 过渡期撕裂是否消失（首要）；
- `kern.sweet_fb` 的 `scanout_us_max` 是否从 ~640 µs 明显升高（升高=fence 真的在等了，预期 1–16 ms）；
- 是否出现 `ring did NOT drain` / `SWEET GPU: submit` 报错或冻屏（出现说明 WAIT_FOR_IDLE 卡住，需回退）。


### 11.6 0300 实测：fence 修好了，但视觉无变化 → 否证「半成品帧」假说

`0300` 引导后实测（round12）：

```
scanout_us_max = 837 us     <- 仍在微秒级，没有出现毫秒级等待
gpu_drops = 27 / scanout_frames = 236   <- gate 确实偶尔挡（fence 现在有意义）
scanout_latched == scanout_frames == 236
```

用户观感：**过渡期撕裂无变化**。

即：`CP_WAIT_FOR_IDLE` 让 fence 变成了真正的完成信号（这是对的，保留），但撕裂**不是**
「半成品帧被推给面板」造成的——GPU 本来就在一帧内画得完（微秒级等待）。

### 11.7 剩下的最可能解释：面板/DSI 带宽（未验证）

现象组合只有它能同时解释：

- 完全静止：面板自刷新自己那块内存，绝不撕裂；
- 大范围更新（解锁、进桌面、首次加载）：撕裂出现；
- 稳定后的小范围更新：撕裂消失。

这与 `HANDOVER-GPU-SCANOUT.md` 里那张带宽表一致：1080x2340x4 = 10.11 MB/帧，60 Hz 需要 607 MB/s；
4 lane @1.5 Gbps 理论 59.4 Hz（零余量），@1.2 Gbps 只有 47.5 Hz。若链路不足，面板一帧内收不完，
表现就是「从上往下走的一条接缝」。而 GPU 侧任何门控都改变不了这个事实。

**下一步取证**：扩展只读探针（`raphael_dsi`，已有 `armed` 与寄存器窗口），读出
DSI 实际 lane 速率 / DSC 是否使能 / INTF 的 line count，用真实数字判定带宽是否够。
若是带宽问题，可行方向只有：启用 DSC、降低像素格式、或把刷新率降到链路上限以内。


## 12. 带宽假设成立（0301 实测，2026-11-29）

### 12.1 测量方法

只读探针 `0301`：每个 vsync 读一次 `DSI_STATUS` bit 2（命令模式 MDP 正在推帧），
累计 `dsi_busy=<busy>/<samples>` 追加到 `kern.sweet_fb` 末尾。不写任何 DSI 寄存器。

### 12.2 数字（区间增量，排除息屏稀释）

| 状态 | delta_busy | delta_samples | 占空比 |
|---|---|---|---|
| 静止（无交互） | 350 | 431 | **81%** |
| 持续滑动 | 366 | 366 | **100%** |

### 12.3 判读

- 静止 81% 说明**面板每个刷新周期都在整帧重发**（autorefresh），一帧 10.11 MB / (0.81 × 16.67 ms) ≈ **749 MB/s**，
  即约 4 lane × 1.5 Gbps —— 正是 `HANDOVER-GPU-SCANOUT.md` §带宽表里「零余量」的那一档。
- 滑动时 **100%**：链路一帧都停不下来，面板永远处于「传输中」，于是新内容只能跟在旧传输后面，
  表现为那条随内容下移的接缝。
- 这同时解释了「静止绝不撕裂、过渡必然撕裂、稳定后小范围更新不易察觉」。

**结论：显示路径是带宽受限，不是同步受限。** 之前 `0296`（swap 完成）、`0299`（ring 门控）、
`0300`（fence 时机）都不改变这条物理事实。`0300` 仍作为正确性修复保留。

### 12.4 三条出路（按代价）

1. **降低发帧率到链路预算内**（0302，`sweetfb_scanrate=N`）：一帧传输留出余量即可消除接缝。
   代价是刷新率上限变低，但换来稳定无撕裂；N 可扫描 30/45/50。
2. **启用 DSC**：压缩后带宽需求降 2–3 倍，可真正跑满 60 Hz。需要面板 DSC 配置与 DSI 侧的 PPS 编程，工作量大。
3. **提高 lane 速率**：ABL 现在给的是 ~1.5 Gbps/lane，SM8150 与这块面板的上限需查证；改 PHY/PLL 风险高。


### 12.5 0302 限速实测：45 Hz 反而更糟 → 纯带宽解释被削弱

`sweetfb_scanrate=45` 引导后用户实测：**桌面滑动的撕裂回来了**（60 Hz、无上限时桌面是干净的）。

这条很重要，它推翻了「只要降低链路占用就能消除接缝」：

- 如果撕裂只是带宽不足，降到 45 Hz 应让占空比从 81% 降到 ~61%，接缝应当消失；
- 实际是**变差**，而且退化的正是原本干净的桌面滑动。

**更合理的解释：接缝与「CTL flush 落在面板刷新周期的什么位置」有关，而不是总带宽。**

- 60 Hz 无上限时，flush 节奏与面板刷新同频，更新恰好落在帧边界，所以桌面干净；
- 限到 45 Hz 后，flush 与面板刷新相位持续漂移，落在**扫描中途**，于是每次更新都带上一条接缝；
- 过渡期的撕裂则是同一机制在「相位被打乱 + 传输变长」下的局部表现。

即：**需要把 flush 对齐到面板的帧边界（vblank/TE）**，而不是减少发帧。
这也是目前唯一还剩的内核侧杠杆：在 `sweet_scanout_show()` 触发 CTL_FLUSH 之前，等面板进入
帧边界窗口（可用已学到的 vsync 相位 `fPhaseAbs`，或 INTF 的 line/tear 寄存器判定）。

**结论修正**：`dsi_busy` 81%/100% 是真实测量，说明链路确实没有余量；但「没有余量」不等于
「必然撕裂」——Android 在同样零余量的情况下靠相位对齐工作。带宽是约束条件，相位对齐才是缺失的机制。

当前最佳可用配置仍是**无速率上限**（`sweetfb_scanrate` 不设），即固化在 recovery 里的 round9。


### 12.6 0303 边界对齐：无变化（实测）

`sweetfb_flushalign=1`（落在扫描中途的 flush 推迟到下一个帧边界，最多两次）引导后，
用户实测：**与之前完全一致**——桌面干净，锁屏仍撕。

说明 `fPhaseAbs` 这条「预测相位」的路不足以消除锁屏那几帧：要么相位预测精度不够，要么撕裂不发生在 flush 的相位上。

### 12.7 进一步收窄：撕裂只在「亮屏」和「解锁后」

追问后用户明确，撕裂出现在：

1. **按电源键亮屏瞬间**；
2. **滑动解锁之后**。

即都是**显示通路的上电 / 换面时刻**，不是持续性现象，也不是停在锁屏不动时的壁纸动画。
范围从「任何过渡」进一步压到「显示 on 后的头几帧」与「解锁换面」。

### 12.8 当前状态（建议收口）

- 桌面 / 应用：滑动、切页、开合 App **无撕裂**（`swapdepth=1` 的功劳），响应正常。
- 锁屏：亮屏瞬间与解锁之后各有短促撕裂。
- 已修并固化：`0296`（锁屏卡死）、`0297`（SSH 链路自愈）。
- `0298`/`0299`/`0302`/`0303` 为否证或 opt-in；`0300` 是正确的 fence 修复，保留。
- 固化在 `recovery` 的仍是 round9（= 0296 + 0297），即当前最佳可用配置。

**剩余两条需要大工程的路**（不适合再用「一轮 CI + 一次引导」去试）：
① DSI PHY 提到 2.2 Gbps/lane，与 Android 的 1.1 GHz 面板时钟对齐（真正拿回 60 Hz 余量）；
② 显示 on 后头几帧的处理（要先能看到那几帧是「内容不全」还是「链路未同步」才能动）。

