# md* 只读探针（已作废，仅存档）

2026-12-08 基带数据面排查时写的一次性内核模块，目标是"在 modem 运行时从 AP 侧
读 modem 私有 RAM"，以便确诊 `d2rm` 的 APN 能力表 / IA ongoing 标志。

> **源码位置**：已移出内核树，归档在
> `/a/modem-work/archive/md-ram-probe-20261208/{mdpeek,mdram,mdram2,mdram3,mdram4}/`
> （不再位于 `drivers/misc/`，也就不会被任何构建扫到）。

| 目录 | 版本 | 状态 |
|---|---|---|
| `mdpeek/` | v1，`memremap` + printk | 会 oops（`__pi_memchr`，ESR 0x9600008a），`rmmod` 卡 D 态 → **废弃** |
| `mdram/`  | v2，`ccci_map_phy_addr` + `copy_from_kernel_nofault` | 同样 oops 过一次 → **废弃** |
| `mdram2/` | v3，mapmode 运行时可切换（0=`ccci_map`、1=`memremap WB`、2=`WC`、3=`__va`） | 可加载，但全部 EFAULT |
| `mdram3/` | v4，结果走 proc read（不依赖 printk） | 全部 EFAULT |
| `mdram4/` | v5，再补 `ioremap`/`ioremap_cache`/`ioremap_wt` | 全部 EFAULT |

## 结论（不要再试）

MT6991 用 **EMI-MPU** 把 modem 私有 RAM（`md_mem_usage@d6000000` 等，DT 全部
`no-map`）保护起来，**modem 运行时 AP 侧读不到**：

- 对照实验：System RAM `0x80000000` 用同样的 `memremap(WB)`/`ioremap_cache`
  可以正常读出内容 → 机制本身没问题；
- modem 私有 RAM `0xd6000000` 用 7 种映射全部 `-EFAULT`
  （`copy_from_kernel_nofault` 返回错误，说明是访问终止而非指针问题）；
- 强行访问会让内核致命错误并**自动重启整机**（本轮因此重启 2 次）。

⇒ 唯一的官方做法是 **MD assert 之后**再 dump（`CCCI_IOC_FORCE_MD_ASSERT 0x4304`），
该操作历史上触发过 NV restore，风险高，未经用户同意不要做。

相关文档：`mainline/doc/MM_DATA_PLANE_ANALYSIS_20261207.md` §10.26、§10.28。
