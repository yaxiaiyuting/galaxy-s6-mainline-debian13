# G9200-CHC (ZEROFLTE_CHN_OPEN) → G9209 基带 overlay 试机预案

**产物位置**（三个变体，目录即 `G9209_FW_DIR` 的取值）：

| 目录 | 变体 | 换了什么 | 用途 |
|---|---|---|---|
| `overlay-g9200-chc-G9200ZCU2ERK2-probe-sbl1/` | **P0** | 只有 `sbl1.mbn`（182 KB） | **信任锚探针**：PBL 校验的第一个镜像，5 秒回答"这个 root 认不认"，不用传 56 MB |
| `overlay-g9200-chc-G9200ZCU2ERK2-qdsp/` | **A0** | 只有 `qdsp6sw.mbn` | 首测：验签名信任 + 验锁是否消失 |
| `overlay-g9200-chc-G9200ZCU2ERK2/` | **A** | `qdsp6sw.mbn` + `apps.mbn` | 推荐：同一次 CHN_OPEN 构建的配套对 |
| `overlay-g9200-chc-G9200ZCU2ERK2-full/` | **B** | 8 个 `.mbn` 全换 | 激进：只在 A 明确"部分生效"时才试 |

每个目录里有 `manifest.json`（sha256 / 来源 / 与原机差异 / 为什么不换）。

---

## 0. 装载器怎么读这些文件（先看懂这一条，后面所有判断都依赖它）

`tools/g9209-sahara.c:130 resolve_path()`：

```c
if (fw_dir && *fw_dir) {
    snprintf(probe, sizeof(probe), "%s/%s", fw_dir, e->name);
    if (stat(probe, &st) == 0) → 用 DIR/<name>
}
→ 否则回落 e->def（/mnt/radio/image/*.mbn，EFS 是 /dev/disk/by-partlabel/m9kefs*）
```

两个直接后果：

1. **overlay 是"逐文件"覆盖，不是整目录替换** —— 只放要换的文件即可，其余自动走 `/mnt/radio/image/` 原机文件。所以 A0 目录里只有 1 个文件是**对的**，不是残缺。
2. **EFS 的匹配名是 `m9kefs1/2/3`（无扩展名）**，不是 `efs1.bin`。本方案**故意不放** `m9kefs*`，让 EFS 落回真实分区 —— EFS 是设备唯一数据，且已实测既不参与校验、也不含锁。

`imgs[]` 表（`tools/g9209-sahara.c:59`）里 image id 是**协议常量**，由装载器写死，与镜像内容无关：
`21 sbl1 / 25 tz / 30 sdi / 23 rpm / 31 mba / 8 qdsp6sw / 28 dsp2 / 6 apps / 16-17-20 m9kefs1-3 / 29 acdb`
→ 本 overlay 保持原 basename，**装载器一行都不用改**。

---

## P0. 先花 5 秒把"信任锚"这个未知数消掉（强烈建议放在最前面）

整套 overlay 唯一的未证明项是"设备 PBL 是否认 G9200 那套三星 root"。探它不需要传 56 MB —— **PBL 校验的第一个镜像就是 `sbl1.mbn`（Sahara id 21）**，而它只有 182 KB：

```bash
G9209_FW_DIR=/home/duanjb666/g9209-mainline-port/基带-modem/overlay-g9200-chc-G9200ZCU2ERK2-probe-sbl1 \
  systemctl restart g9209-modem.service
journalctl -u g9209-modem -f --no-pager | grep -E 'fw_dir|image id=|END_IMAGE_TX|status='
```

| 结果 | 含义 | 下一步 |
|---|---|---|
| `image id=21` 之后 **PBL/SBL1 继续往下要 image id=25** | ★ **root 被信任**（认证过了才会有下一个 HELLO） | 立刻回滚，改跑 A0 → A |
| `image id=21` 传输完 `status=0`，然后**卡住 / MHISTATUS=0x101** | **root 不被信任** | 结论定死：跨 PKI 不可用。转去找**同 root（`b7d5551d…`）**的 G9209/G9200 版本，别再在 overlay 上花时间 |
| 传输阶段就报 `image id=21 failed with status!=0` | Sahara 层就拒（格式/长度） | 本次证据不支持（sbl1 两版 ehsize/entry `0xf8004000`/布局零差异），出现就是不预期，回滚并记录 |

**这一步零副作用的理由**：sbl1 只有 182 KB、失败也只是基带不启动；不写 RADIO、不碰 EFS，去环境变量 restart 就回到现状。而且它是"纯签名探针"——两版 sbl1 的块外差异只有 36 B，几乎可以当成"同一份代码换了个签名"，所以它测出来的结论**只关于签名信任，不掺功能差异**。

---

## A0. 最小方案：只换 qdsp6sw.mbn（P0 通过后跑这个）

```bash
# 手机侧（root@192.168.5.34）
G9209_FW_DIR=/home/duanjb666/g9209-mainline-port/基带-modem/overlay-g9200-chc-G9200ZCU2ERK2-qdsp \
  systemctl restart g9209-modem.service

# 立刻看装载器日志里的 fw_dir 与图片名，确认 overlay 真的生效
journalctl -u g9209-modem -f --no-pager | grep -E 'fw_dir|image id=|END_IMAGE_TX|status='
```

期望在加载 `image id=8 (qdsp6sw.mbn)` 那一行看到路径落在 overlay 目录里（而不是 `/mnt/radio/image/`）。**这一步必须先确认，否则后面的结论全部作废。**

### A0 三种结果怎么判

| 现象 | 含义 | 下一步 |
|---|---|---|
| Sahara 传输完 → **MHI 出现 / MHISTATUS 正常** → 基带起来 | ★ 签名信任通过 + 新策略生效 | 直接进 A（加 apps），然后查 SIM：`mmcli -m 0` / `qmicli -d ... --uim-get-card-status` |
| Sahara 传输完（`END_IMAGE_TX status=0`）但 **MHI 不出现 / MHISTATUS=0x101** | **PBL 不认这套证书根**（和之前"改 1 个字节"的现象同型） | 立刻回滚（见 C），把结论定死为"跨 PKI 不可用"，转去找**同 root 的 G9209/G9200 版本** |
| 传输阶段就报错（`image id=8 failed with status!=0`） | Sahara 层就拒（镜像格式/长度/ID 不符） | 回滚，说明连协议层都不兼容（本次证据不支持这一种：ELF 头 e_machine=164、entry=0x1300000、22 个 phdr 与原机完全一致） |
| `Card state` 从 `error: unknown (10)` 变成 `present` / `no-atr` 消失 | 目标达成 | 记录，进 A/B 做完整验证 |

**A0 是判定"信任锚"这件事最便宜的一次实验**：只动 1 个文件、失败也只影响基带启动，EFS/NV 一个字节不碰。

---

## A. 保守方案：qdsp6sw + apps

```bash
G9209_FW_DIR=/home/duanjb666/g9209-mainline-port/基带-modem/overlay-g9200-chc-G9200ZCU2ERK2 \
  systemctl restart g9209-modem.service
```

只在 A0 已证明"签名被接受"之后跑。`apps.mbn` 与原机 **program header 0 差异**（14 个 phdr 全同、entry 0x0、e_machine 40），换它是为了把 AMSS 侧的 CTC 品牌串（103 处）也清掉，并让 qdsp6sw 与 AMSS 侧的构建号对齐。

失败表现与回滚同 A0。预期新增风险：`apps.mbn` 与原机 qdsp6sw **配套关系**变化 → 若出现基带能起但 QMI 服务枚举不全（`qmicli --dms-get-operating-mode` 报 NotSupported 之外的新错误），先退回 A0 定位。

---

## B. 激进方案：8 个 .mbn 全换

```bash
G9209_FW_DIR=/home/duanjb666/g9209-mainline-port/基带-modem/overlay-g9200-chc-G9200ZCU2ERK2-full \
  systemctl restart g9209-modem.service
```

**只在 A 出现"基带起了但功能不全（例如卡槽状态没变、或某个子系统起不来）"时才试。** 理由：`sbl1/tz/sdi/rpm/mba/dsp2` 这 6 个换成新签名后，**每次上电要连续过 6 次不同的签名校验**，任何一次不认都会以同样的静默方式失败（`MHISTATUS=0x101`），排查面从 1 个文件扩大到 8 个。

一个有用的判据：`tz.mbn` 与 `sdi.mbn` 的**可执行代码与原机逐字节相同**（差异 100% 落在签名块内）。所以如果 B 失败而 A 通过，问题**不可能**出在 tz/sdi 的功能差异上，只可能是签名信任或 rpm/mba/dsp2 的真代码差异 —— 这个结论能省掉一轮排查。

**acdb.mbn 永远不要换**（per-board 音频校准，两版差 25.6%，换了会改变校准）；本 overlay 里没放它，装载器自动回落原机。

---

## C. 失败表现与回滚

### C.1 回滚（一条命令，所有方案通用）

```bash
# 去掉环境变量再 restart 即回到原机固件
systemctl restart g9209-modem.service
# 确认 fw_dir 变回 (default)
journalctl -u g9209-modem -b --no-pager | tail -50 | grep fw_dir
```

因为 overlay 走的是**环境变量**而不是写 `/mnt/radio`，回滚是"零写入"的：分区里一个字节都没变过，不存在"刷坏了"的状态。**不要**为了回滚去写 `/dev/disk/by-partlabel/*`。

如果 unit 里把 `G9209_FW_DIR` 写进了 `Environment=`，用 drop-in 覆盖回空：

```bash
systemctl edit g9209-modem.service     # 加 [Service] Environment=G9209_FW_DIR=
systemctl daemon-reload && systemctl restart g9209-modem.service
```

### C.2 各类失败的特征串

| 特征 | 出处 | 含义 |
|---|---|---|
| `END_IMAGE_TX ... status=0` 但之后没动静 | sahara 装载器 | Sahara 收下了，**AMSS/认证**这一关没过 |
| `MHISTATUS=0x101` | MHI 寄存器 | 基带没进入可服务状态（与"改字节"失败完全同型） |
| `image id=8 failed with status=N` | sahara 装载器 | Sahara 层就拒（本次证据不预期） |
| PCIe 上等不到 `17cb:0300` | `lspci -nn` | 同上：AMSS 没起来，不用去查 PCIe/PHY |
| `Card state: 'error: unknown (10)'` 仍在 | uimdrv | 基带起来了但锁还在 / 或仍是老镜像 |

### C.3 必须写清楚的边界

- 这套 overlay **只从宿主侧换镜像**，不碰 `RADIO` 分区、不碰 EFS、不碰 `/dev/disk/by-partlabel/*`。
- 基带若因签名不被信任而起不来，是**可恢复**的：拔掉环境变量 restart 即可回到现状。
- 唯一的不可逆风险是 **EFS 被写坏**，而本方案根本不覆盖 EFS（overlay 里没有 `m9kefs1/2/3`），所以这条风险为 0。

---

## D. 唯一没证明的事：证书信任锚

两边的证书链都是三星官方签发的，但**不是同一套 PKI**：

| | G9209 原机（ZEROFLTE_CHN_CTC） | G9200 CHC（ZEROFLTE_CHN_OPEN） |
|---|---|---|
| leaf 有效期 | Sep 18 2018 – Sep 13 2038 | Nov 7 2018 – Nov 2 2038 |
| AttestationCA serial | `54CF1861` | `54EE6CF6` |
| Root CA serial | `54CF1860` | `54EE6CF4` |
| Root 公钥 sha256[:12] | `b7d5551d8884` | `cf9bd018760a` |

**root 的 RSA 模数不同**（不是同一个密钥换了个序列号），即两条独立 PKI。设备侧是否同时信任两个根，只能由 A0 这次实验回答。

> 提醒一句别误判：如果 A0 失败，**不代表镜像有问题**（结构与原机逐项一致：ELF 头相同、22 个 phdr、相同的 hash 段布局 `[hash表 0x2e8][sig 0x100][证书槽 0x1800]`），只说明这一代 MDM9635 的 ROM 只烧了这一套根。那时候的正确动作是去找**同 root（`b7d5551d…`）的 G9209/G9200 版本镜像**，而不是回去改字节。
