# CLI 短指令位保留表（docs/cli-reserved.md）

> 依据 SPEC.md V1.4 §6.1 规则六：短指令位一经发布永不变更语义；新增能力优先长指令。
> 本表是 `src/cli/spec.cpp` 声明表的镜像登记，两处必须同批修改（AGENTS.md 硬规则六）。
> `tools/check_cli_reserved.py` 在 ctest 中逐字比对两处；`-V/--version` 由解析框架提供，不在声明表内。

## 已占用短位

| 短位 | 长指令 | 类别 | 登记版本 | 备注 |
|:---:|:---|:---|:---:|:---|
| `-a` | `--add` | 动作 | V1.3 | |
| `-u` | `--update` | 动作 | V1.3 | |
| `-s` | `--sync` | 动作 | V1.3 | |
| `-d` | `--delete` | 动作 | V1.3 | V1.3 前曾被表 6-2 选项 `--dict` 复用，V1.4 修复 |
| `-x` | `--extract` | 动作 | V1.3 | |
| `-e` | `--extract-flat` | 动作 | V1.3 | |
| `-l` | `--list` | 动作 | V1.3 | V1.3 前曾被表 6-2 选项 `--level` 复用，V1.4 修复 |
| `-t` | `--test` | 动作 | V1.3 | |
| `-b` | `--benchmark` | 动作 | V1.3 | |
| `-c` | `--checksum` | 动作 | V1.3 | |
| `-i` | `--info` | 动作 | V1.3 | |
| `-?` | `--help` | 选项 | V1.3 | 早期视图；别名 `--usage` |
| `-V` | `--version` | 选项 | V1.3 | 解析框架内置，不在 `spec.cpp` 声明表 |
| `-n` | `--yes` | 选项 | V1.3 | |
| `-q` | `--quiet` | 选项 | V1.3 | |
| `-v` | `--verbose` | 选项 | V1.3 | 可重复计数 |
| `-r` | `--recursive` | 选项 | V1.3 | |
| `-m` | `--solid` | 选项 | V1.3 | |
| `-f` | `--format` | 选项 | V1.3 | 取值 |
| `-z` | `--level` | 选项 | **V1.4** | 取值 0-9；由 `-l` 改定（避让动作 `-l/--list`） |
| `-j` | `--threads` | 选项 | V1.3 | 取值 n/all |
| `-o` | `--out` | 选项 | V1.3 | 取值 |
| `-p` | `--password` | 选项 | V1.3 | 取值；裸 `-p` 归一为 `--password-prompt` |

## 仅长指令（短位保留）

`--dict`（V1.4 起取消原 `-d` 短位，避让动作 `-d/--delete`）、`--convert`、`--merge`、`--volume`、`--overwrite`、`--keep-old`、`--skip`、`--include`、`--exclude`、`--sfx`、`--sfx-prompt`、`--sfx-icon`、`--scan`、`--scan-command`、`--stdin`、`--stdout`、`--json`、`--progress`、`--log`、`--algorithm`、`--password-file`、`--password-prompt`、`--codepage`、`--preset`、`--extract-mode`、`--post-action`。

## 空闲短位

`-g`、`-h`、`-k`、`-w`、`-y`（`-h` 惯例留给未来决策，不与 `--help/-?` 混淆）。

## 历史决议

- **V1.4（2026-12-06）**：修复 V1.3 表 6-1/6-2 双重占用——动作 `-l`/`-d` 为附录 B.2 竞品迁移锚点且属 P0，按规则六冻结原则保留；选项让位：`--level` 改 `-z`，`--dict` 仅存长指令。
