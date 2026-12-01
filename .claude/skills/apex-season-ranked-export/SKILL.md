---
name: apex-season-ranked-export
description: Export Apex season and ranked-period tables (seasonNN stgs, ranked2Pt0Periods + calevents) from common.rpak with RSX, including ranked_and_calevents_full.json for ApexHeadless. Use when the user says 导出赛季/排位, mentions ranked_and_calevents_full, export_ranked_periods, export_season_guids, stats.seasons slots, a new season, or a new ranked split.
---

# 赛季 / 排位周期导出

从 `common.rpak`（自动套 `common(01).rpak`）导 `settings/base_itemflavors.rpak` 的两个数组和每个 flavor 的 stgs，产出赛季 GUID 表、排位周期表和 ApexHeadless 用的 `ranked_and_calevents_full.json`。

所有命令在项目根目录执行：

`D:\code\rsx`

原理见 `docs\01-season-guids.md`、`docs\02-ranked-periods.md`。

## 固定路径

| 项 | 路径 |
|---|---|
| 游戏 pak | `D:\Apex\paks\Win64`（这台机是 `Z:\Apex\paks\Win64`，用 `--paks` 改） |
| RSX | `D:\code\rsx\bin\Release_NoGui\rsx.exe` |
| 赛季 GUID | `tools\export_season_guids.py` |
| 排位周期 + 全表 | `tools\export_ranked_periods.py` |
| 默认输出 | `exported_seasons\`（换日期时用 `--out exported_seasons_YYYYMMDD`，不要覆盖旧目录） |

## 1. 导出

```bat
python -I tools\export_season_guids.py
python -I tools\export_ranked_periods.py
```

只重建表（已经导过 stgs 之后）：

```bat
python -I tools\export_ranked_periods.py --from-existing
```

先看命令不执行：加 `--dry-run`。pak 不在默认位置时加 `--paks Z:\Apex\paks\Win64`。

## 2. 产出

| 文件 | 内容 |
|------|------|
| `season_guids.csv` / `.txt` | seasonNN 的 guid64 / uniqueId / SAID |
| `ranked_period_saids.csv` | Ranked 2.0 + 老 BR + 竞技场三张表 |
| `ranked_and_calevents_full.csv` | 两个数组全量（含杯赛、里程碑） |
| `ranked_and_calevents_full.json` | 同上，**ApexHeadless 的 `net/PdataStats.cpp` 读这一份**（`itemType` / `assetName` / `SAID` / `parentItemFlavor` / `rankv2split` / `defaultStartTime` / `defaultFinishTime`） |

## 3. 核对（新赛季/新 split 后必做）

1. 赛季数 = `calevent_season` 条数，应该从 season01 连续到当前赛季；排位数 = `calevent_rankedperiod` + `ranked_2pt0_period`。
2. 这两个数要和 ApexHeadless 的 `pdata_schema.json` 里的重复块数一致：`battlepass_level_split_2` 出现次数 = 赛季块数，`games_completed` 出现次数 = 排位块数。不一致时 PdataStats 会打 `labels may be off`（块下标按顺序翻译，多/少一块就会错位）。
3. 工具输出最后一行会打印 `N rows, X seasons, Y ranked periods`；把 JSON 拷到 ApexHeadless 后，启动日志里应是 `[pdata] ranked_and_calevents_full.json seasons=X ranked=Y`，且没有 `labels may be off`。

## 4. 交付给 ApexHeadless

```powershell
Copy-Item exported_seasons\ranked_and_calevents_full.json <TheiaDecrypt>\ApexHeadless\ranked_and_calevents_full.json
```

构建时 vcxproj / CMake 会把它拷到 exe 旁（和 `pdata_schema.json` 一起更新；换赛季时两份文件同一次提交）。
