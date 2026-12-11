# SAD Linux —— fastfetch 开机横幅

**SAD** = **S**amsung **A**ctually **D**isaster

给这台 SM-G9209（Exynos 7420 + Debian 13 + GNOME 48 Wayland）配一套会自嘲的开机横幅：
17 行 × 29 列的死鱼眼企鹅，右侧字段严丝合缝对齐。

**两档详细度**（因为字段堆到 22 个就会把 logo 压扁）：

| 触发方式 | 配置 | 内容 | 行数 |
|---|---|---|---|
| 打开终端（自动） | `config-lite.jsonc` | 14 字段 | **17 行，和 logo 齐平** |
| `sad-fetch` | `config.jsonc` | 22 字段 + 2 彩蛋 | 26 行 |
| `sad-fetch-lite` | `config-lite.jsonc` | 14 字段 | 17 行 |
| 裸跑 `fastfetch` | `config.jsonc` | 全版 | 26 行 |

下面是**简版**的实际样子：

```
             .--------.          root@sad
           .'          '.        --------
          /  ____  ____  \       OS:              SAD Linux 1.0 (SAD Ain't Dead)
         |  ( _o )( o_ )  |      Origin:          Samsung Actually Disaster
         |     \____/     |      Base:            Debian GNU/Linux 13 (trixie) aarch64
        /|    .'    '.    |\     Host:            Samsung Galaxy S6 (SM-G9209)
       / |   /        \   | \    Kernel:          Linux 7.4.0-rc5-dirty-camera
      |  |  |          |  |  |   Uptime:          34 分
      |  |  |          |  |  |   Bootloader:      S-Boot -> uniLoader
      |  \  \          /  /  |   CPU:             Exynos 7420 (8) @ 2.10 GHz
       \  '. '.      .' .'  /    GPU:             Mali-T760 MP8 (Panfrost / Mesa 25.0.7)
        '._  '--------'  _.'     Display:         1440x2560 @ 60 Hz [DECON7/DSIM]
           /===\    /===\        Modem:           Qualcomm MDM9635 (4G LTE / VoLTE / SMS)
          `----'    `----'       DE:              GNOME 48.7
                                 Shell:           bash 5.2.37
              SAD Linux          Memory:          1.57 GiB / 2.80 GiB (56%)
      Samsung Actually Disaster  Swap:            483 MiB / 11.00 GiB (4%) · /swapfile + /dev/zram0
                                 zram:            471 MiB → 164 MiB（2.9:1，省 65%，lz4）
                                 Motivation:      Pure spite
                                 Samsung Support: /dev/null
```

---

## 装

```bash
cd rootfs/sad-linux
sudo ./setup-sad-linux.sh                  # 装给 root（本机当前只有 root）
sudo ./setup-sad-linux.sh --user alice     # 装给普通用户
sudo ./setup-sad-linux.sh --hostname       # 顺手把 hostname 改成 sad（标题才显示 root@sad）
sudo ./setup-sad-linux.sh --check          # 只检查依赖和现状
sudo ./setup-sad-linux.sh --uninstall      # 摘掉钩子和配置
```

装完新开一个终端就会看到**简版**。要看全版：

```bash
sad-fetch        # 全版，22 字段
sad-fetch-lite   # 简版，14 字段
```

**依赖**：`fastfetch`（Debian 13 自带 `apt install fastfetch`，本机实测 2.40.4）

---

## 文件

| 文件 | 作用 |
|---|---|
| `sad.txt` | 17×29 死鱼眼企鹅，带 `$1..$4` 调色占位符（fastfetch logo） |
| `sad-plain.txt` | 同图案无着色版（用于 motd / vim 启动页之类） |
| `config.jsonc` | fastfetch **全版**配置：22 个字段 + 2 个彩蛋（`sad-fetch` 用）|
| `config-lite.jsonc` | fastfetch **简版**配置：14 个字段（开机自动跑这个，17 行和 logo 齐平）|
| `sad-fetch-fields.sh` | 字段取值器，13 个子命令，每个都带 fallback |
| `bashrc-snippet.sh` | 带守卫的 `.bashrc` 钩子（只在交互式 shell 跑） |
| `setup-sad-linux.sh` | 安装/卸载/检查 |

### 配色

```
$1  38;5;242   灰黑（羽毛）
$2  37         白（肚皮）
$3  38;5;214   橙（嘴 / 脚）
$4  38;5;203   珊瑚红（字）
```

字段的 key 和 title 都用 203（珊瑚红），和 `$4` 同一色号。

### 字段

| 字段 | 取值方式 |
|---|---|
| OS | 静态 `SAD Linux 1.0 (SAD Ain't Dead)` |
| Origin | 静态 `Samsung Actually Disaster` |
| Base | `/etc/os-release` 的 `PRETTY_NAME` + `uname -m` |
| Host | `/proc/device-tree/model`，去掉板级代号（`zeroflte`）只留型号 |
| Kernel | `uname -sr` |
| Uptime | `/proc/uptime`，按 天/小时/分 分档 |
| Bootloader | 静态 `S-Boot -> uniLoader` |
| CPU | `/proc/cpuinfo` 的 Hardware + `nproc` + 大核 `cpuinfo_max_freq` |
| GPU | 遍历 `/sys/class/drm/card*` 找 `panfrost`，型号从 `14ac0000.gpu` 的 compatible 取，Mesa 版本从 dpkg |
| Display | `/sys/class/drm/card*-*/modes`，刷新率 DSI 面板无 EDID 故兜底 60 |
| Modem | 看 `/sys/bus/pci/devices/0001:01:00.0` 或 `/dev/wwan0qmi0` 是否存在 |
| Battery | `max77843-fuelgauge`：capacity/status/voltage_now/temp，健康度 = charge_full/charge_full_design；交流状态从 `max77843-charger` 的 online |
| DE | `gnome-shell --version` + `$XDG_SESSION_TYPE` |
| Terminal | `$VTE_VERSION`（gnome-terminal 系）/ `$KONSOLE_VERSION` / `$TERM_PROGRAM` / `$TERM` 逐级退回 |
| Shell | `$BASH_VERSION` |
| Packages | `dpkg-query -W` 计数 |
| Locale | 会话变量 → `/etc/locale.conf` → `/etc/default/locale` → `locale`（详见下面的坑） |
| Memory | `/proc/meminfo` 的 `MemTotal`/`MemAvailable`，带百分比 |
| Swap | `/proc/swaps` 汇总**所有**条目（本机是 `/swapfile` 8 GiB + `/dev/zram0` 3 GiB 两块），带百分比和来源 |
| zram | `zram0/mm_stat` 的 `orig_data_size`/`compr_data_size`，算压缩比和省下的百分比 |
| Disk | `df -B1 --output=used,size,pcent /` + `findmnt` 拿 fstype 和源设备 |
| Local IP | `ip -4 -o addr show` 汇总所有非 `lo` 地址 |
| Motivation | 静态 `Pure spite` |
| Samsung Support | 静态 `/dev/null` |

单独查某个字段：
```bash
sad-fetch-fields.sh gpu        # Mali-T760 MP8 (Panfrost / Mesa 25.0.7)
sad-fetch-fields.sh all        # 一次列全部 13 个
```

---

## 窄终端折行问题（2026-12-12 实测踩到）

在手机上第一次截图时发现长字段全在折行：

```
GPU:             Mali-T760 MP8 (Panfrost / Mesa
25.0.7)
Display:         1440x2560 @ 60 Hz [DECON7/DSIM
]
Battery:         94% [AC 已接, 充电中] 3.89V 29
.1°C 健康 88% (2264/2546 mAh)
```

算一下就明白错在哪：

```
logo 29 列 + 左内边距 1 + 右内边距 2 = 32 列
key 宽 18
→ 值从第 50 列开始
→ 80 列窗口只剩 30 字符，而 GPU 那条要 37 个
```

**四步修正**（全在 `config-lite.jsonc` 里）：

| 改动 | 省下 |
|---|---|
| logo 右内边距 `2 → 0` | 2 列 |
| `key.width` `18 → 11` | 7 列 |
| 长字段改用 `short` 变体 | 值从 40+ 压到 13~30 |
| `Samsung Support` → `Samsung` | key 短 8 字符 |

结果：值从第 41 列开始，最长值 30 字符（OS 那行）→ **41+30 = 71，实际最宽 69 列**。

### `short` 变体怎么用

```bash
sad-fetch-fields.sh gpu short
#   Mali-T760 MP8                        （全版：Mali-T760 MP8 (Panfrost / Mesa 25.0.7)）
sad-fetch-fields.sh display short
#   1440x2560 @ 60 Hz                    （全版带 [DECON7/DSIM]）
sad-fetch-fields.sh modem short
#   MDM9635 (LTE/VoLTE)                  （全版：Qualcomm MDM9635 (4G LTE / VoLTE / SMS)）
sad-fetch-fields.sh battery short
#   93% 已充满 29.5°C                     （全版：93% [AC 已接, 已充满] 4.22V 29.3°C 健康 91% (2319/2546 mAh)）
sad-fetch-fields.sh swap short
#   379 MiB / 11.00 GiB (3%)             （全版带 · /swapfile + /dev/zram0）
sad-fetch-fields.sh zram short
#   373→117 3.2:1 lz4                    （全版：373 MiB → 117 MiB（3.2:1，省 68%，lz4））
sad-fetch-fields.sh kernel short
#   7.4.0-rc5-dirty-camera               （全版带 "Linux " 前缀）
```

**全版（`sad-fetch`）没做窄终端优化** —— 它有 22 字段、key 宽 18，
需要 **≥110 列**才不折行。想看全版就把终端拉宽或调小字号。

---

## Swap 与 zram 为什么分成两行

本机的 swap 不是一块，而是两块，优先级不同：

```
$ cat /proc/swaps
Filename        Type       Size      Used      Priority
/swapfile       file       8388604   0         10
/dev/zram0      partition  3145724   494104    100     ← 优先级更高，先用它
```

- **`Swap` 行**汇总全部（`/proc/swaps` 每行累加），并列出用了哪几块
- **`zram` 行**单独看压缩效率：`orig → compr`（压缩比、省下百分比、当前算法）

`zram0/mm_stat` 的字段顺序（内核 4.19+ 稳定）：

```
orig_data_size  compr_data_size  mem_used_total  mem_limit  mem_used_max  same_pages  ...
```

只取前两个算压缩比，因为后几个字段在不同内核/补丁上顺序会变。

本机当前：`471 MiB → 164 MiB`，压缩比 2.9:1，省 65%，算法 `lz4`
（`comp_algorithm` 里可选 `lzo-rle lzo [lz4] lz4hc zstd`，方括号是当前生效项；
另外还有一个 `g9209-zram-recompress.timer` 每小时用 `lz4hc` 重压冷页）

---

## 踩过的两个坑（fastfetch 2.40.4 实测）

### 坑 1：Command 模块的字段名是 `"text"`，不是 `"shell"`

```jsonc
// ✗ 静默失效，整个模块不输出，也不报错
{ "type": "command", "key": "GPU", "shell":  "/usr/local/bin/sad-fetch-fields.sh gpu" }

// ✓ 正确
{ "type": "command", "key": "GPU", "text":   "/usr/local/bin/sad-fetch-fields.sh gpu" }
```

实测 `"text"` 能跑，`"shell"` / `"format"` / `"output"` 全部静默忽略。

### 坑 2：Custom 模块的 `format` 为空时会**沿用上一个 custom 的值**

```jsonc
{ "type": "custom", "key": "A", "format": "VAL-ONE" },
{ "type": "custom", "key": "B", "shell":  "echo whatever" },   // 字段名写错，format 为空
{ "type": "custom", "key": "C", "output": "echo whatever" }    // 同上

// 实测输出：
//   A: VAL-ONE
//   B: VAL-ONE     ← 不是空，是抄了 A
//   C: VAL-ONE
```

**⇒ 这个行为很容易让人误以为"配置生效了"。** 排查时一定要用完全不同的值逐个验证。

### 坑 3：并排布局依赖光标定位转义，`cat` 出来的样子是折叠的

fastfetch 实际输出是先打 logo，再用 `\e[<n>A`（上跳）+ `\e[<n>C`（右移）把光标移回去打字段。
所以：

```bash
fastfetch | cat              # 看起来是"logo 在上、字段在下"—— 假的
fastfetch                    # 在真终端里才是并排
```

要验证渲染结果，得把光标转义解释一遍（本仓库调试时用过一个小 Python 渲染器）。

### 坑 4：非 TTY 环境下 fastfetch 会退化成折叠布局

`ssh host fastfetch`（不分配 TTY）会看到堆叠输出。要测并排效果必须 `ssh -t` 或直接在终端里跑。

### 坑 5：fastfetch 给子进程设了 `LC_ALL=C`，会把 Locale 字段吃成 C

Command 模块跑脚本时会带上 `LC_ALL=C` 之类的环境。所以：

```bash
# ✗ 这样写会输出 C
l=${LC_ALL:-${LANG:-}}
[ -z "$l" ] && l=$(cat /etc/locale.conf ...)   # 永远走不到，因为 LC_ALL 非空

# ✓ 必须先丢掉"没配置"的值，再 fallback
case "$cand" in ""|C|POSIX|C.*|POSIX.*) continue ;; esac
```

而且 `locale` 命令在无 `LANG` 的环境里**自己也报 `C`** —— 那是默认值，不是系统设置。
本机真实配置在 `/etc/locale.conf`（`LANG=zh_CN.UTF-8`）。

实测五个场景：

| 环境 | 输出 |
|---|---|
| `LC_ALL=C` | `zh_CN.UTF-8` ✓ |
| `LC_ALL=C` + 清空 `LANG` | `zh_CN.UTF-8` ✓ |
| `LANG=zh_CN.UTF-8` | `zh_CN.UTF-8` ✓ |
| `LC_ALL=ja_JP.UTF-8 LANG=zh_CN.UTF-8` | `ja_JP.UTF-8` ✓（显式优先）|
| 全清空 | `zh_CN.UTF-8` ✓ |

---

## hostname 说明

`title` 模块显示的是 `<user>@<hostname>`。要得到截图里的 `root@sad`：

```bash
sudo ./setup-sad-linux.sh --hostname
# 等价于：
hostnamectl set-hostname sad
sed -i -E 's|^127\.0\.1\.1.*|127.0.1.1\tsad|' /etc/hosts
```

改回来：`hostnamectl set-hostname <原名>` 并同步 `/etc/hosts`。

**本机当前状态：hostname 已从 `g9209` 改为 `sad`（2026-12-12）。**

---

## 守卫逻辑

`.bashrc` 里追加的是：

```bash
if [[ $- == *i* ]] && [[ -z "${SAD_NO_FETCH:-}" ]] && command -v fastfetch >/dev/null 2>&1; then
    _sad_cfg="${HOME:-/root}/.config/fastfetch/config-lite.jsonc"
    [ -f "$_sad_cfg" ] || _sad_cfg=""      # 简版缺失时退回默认配置，不至于啥都不显示
    if [ -n "$_sad_cfg" ]; then
        fastfetch --config "$_sad_cfg"
    else
        fastfetch
    fi
    unset _sad_cfg
fi
```

三道守卫：

1. `[[ $- == *i* ]]` —— 只在**交互式** shell 跑。`scp`、`sftp`、`ssh host cmd`、管道都不会触发
2. `[[ -z "${SAD_NO_FETCH:-}" ]]` —— 临时关掉：`SAD_NO_FETCH=1 bash`
3. `command -v fastfetch` —— 没装就静默跳过（不会因为缺包就在每次开终端时报错）

实测：
```
非交互 bash          → 无输出 ✓
SAD_NO_FETCH=1 bash -i → 0 次   ✓
bash -i（正常）        → 弹出   ✓
```
