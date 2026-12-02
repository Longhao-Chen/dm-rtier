# docs/ 文档索引

本目录收纳 `dm-rtier` 项目的详细中文文档与上游 bug 报告。文档只写稳定的事实
（以代码为准），并在事实漂移时同步更新。

## 内容文档

| 文档 | 定位 | 面向读者 |
| --- | --- | --- |
| [`usage.md`](usage.md) | 使用手册：构建/安装、dmradm 全部命令、模块参数与调参、SSD 故障→checkpoint 恢复演练、开机自启与参数持久化、排查与安全须知 | 用户 / 运维 |
| [`design.md`](design.md) | 总体设计：架构、I/O 数据流、reclaim / promotion / shadow / discard 子系统协议、合并迁移管理器、per-target 参数、并发与锁模型、与上游差异、代码地图 | 内核/工具开发者 |
| [`metadata-format.md`](metadata-format.md) | 磁盘格式逐字段（超级块、元数据区、映射表/位图、checkpoint 镜像）+ runt zone + 恢复语义 | 格式/恢复相关开发者 |
| [`status-protocol.md`](status-protocol.md) | `rtier_status()` / `dmradm --status` / `--dump` / `--json` 的逐 token 协议与扩展约定 | 监控/脚本/解析器作者 |

## 专题文档

| 文档 | 内容 |
| --- | --- |
| [`pathb-protocol.md`](pathb-protocol.md) | 路径 B（读热路径无锁、读无 cw）的读写者协议正确性论证 |
| [`qos-ioprio.md`](qos-ioprio.md) | SMR 流量 QoS 分层（块层 ioprio）调研：kcopyd 硬编码 ioprio、mq-deadline 优先级、方案取舍、顺序约束收窄 |
| [`upstream-issue-dm-zoned-null-deref.md`](upstream-issue-dm-zoned-null-deref.md) | 上游 `dm-zoned` 空指针解引用 bug（本分支已修，上游未修） |
| [`upstream-issue-check-segfault.md`](upstream-issue-check-segfault.md) | 上游 `dmzadm --check` 段错误 bug 报告 |

## 与仓库其他文档的分工

- `../README.md` —— 精简速览（依赖 / 安装 / 快速使用 / 安全须知），细节指向本文档集。
- `../tools/README.md`、`../tools/man/dmradm.8` —— dmradm 工具自身的中文文档
  与 man 手册。
- `../tests/README.md` —— 测试套件用法。

> **同步纪律**：本文档集的事实以代码为准；任何文档写完后都应 grep 代码交叉
> 核对（参数表对照 `module_param` 声明、命令表对照 `dmradm.c`/man 页、状态段
> 对照 `rtier_status()` 实现、磁盘结构对照 `dmr.h`）。发现文档与代码不一致时，
> 以代码为准并修正文档。
