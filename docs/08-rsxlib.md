# rsxlib.dll：在进程里直接读 rpak

`rsxlib.dll` 是编成 DLL 的 RSX，接口是纯 C。navdemo 之类的程序直接链接它，传 pak 目录和图名，就能在内存里拿到 [06](06-map-collision-export.md) 那套 `collision_maps\<图>\` 里的全部数据，不用再先跑 `export_map_collision.py`、再读文件。另外也能取资源列表、wrap 文件（脚本、`.ent`、`.nm` 等）和 settings / 武器 / datatable 的文本。

头文件：`src/rsxlib/rsxlib.h`（不依赖 RSX 的任何头文件）。测试程序：`src/rsxlib/test/rsxlib_test.cpp`（只用这个头和 `rsxlib.lib`，用法和 navdemo 一样）。

## 构建

```bat
msbuild rsx.sln -p:Configuration=Release_Lib -p:Platform=x64 -m
```

产出在 `bin\Release_Lib\`：`rsxlib.dll`、`rsxlib.lib`（导入库）、`rsxlib.pdb`、`rsxlib_test.exe`。`Release_Lib` 从 `Release_NoGui` 派生（没有 DX 设备、curl、opus），不需要 vcpkg。exe 的几个配置不受影响。

运行时依赖和 `rsx.exe` 相同：VC++ 2015-2022 运行库（`MSVCP140`、`VCRUNTIME140(_1)`、`VCOMP140`）、系统自带的 `D3DCOMPILER_47.dll`。

## 生命周期和线程

```
rsx_init → rsx_map_open → 查询 … → rsx_map_close → rsx_shutdown
         ↘ rsx_load → rsx_asset_* / rsx_wrap_read / rsx_model_collision … → rsx_unload ↗
```

- RSX 把已加载的 pak 放在全局变量里，**一个进程同时只能装一套 pak**。`rsx_load` 和 `rsx_map_open` 都会先卸载当前这套。
- 除了 `rsx_map_get_*` / `rsx_map_find_*` / `rsx_map_file_*`，所有函数都持同一把全局锁；多线程调用会排队执行，不会并行。
- `rsx_map_open` 返回的 map 自带一份数据拷贝，默认打开完就把 pak 卸载（`RSX_MAP_KEEP_LOADED` 可以保留）。map 的查询函数不加锁，任何线程都能调，和其他 rsxlib 调用并行也没问题。
- 出错时返回非 0 的 `rsx_status`，`rsx_last_error()` 给出原因（按线程保存）。
- DLL 分配的缓冲区用 `rsx_free` / `rsx_files_free` 释放；map 返回的指针在 `rsx_map_close` 之前一直有效，不要释放。
- `FreeLibrary` 之前先调 `rsx_shutdown`。

## navdemo：文件 → 接口对照

| `collision_maps\<图>\` 里的文件 | rsxlib |
|---|---|
| `client/wrap/maps/<bsp>.bsp.<LLLL>.client.bsp_lump` | `rsx_map_get_lump(map, 0xLLLL, &data, &size)`，字节相同 |
| `client/wrap/maps/<图>_*.ent`（来自 `<图>_client_temp`） | `rsx_map_find_file(map, "client/wrap/maps/<图>_script.ent")` 等 |
| `server_temp/wrap/...`（`.ent`、`navmesh/<图>/*.nm`、…） | `rsx_map_find_file(map, "server_temp/wrap/maps/<图>.ent")`，或用 `rsx_map_file_count` / `rsx_map_get_file` 遍历 |
| `overview/wrap/resource/overviews/<图>.txt` | `rsx_map_find_file(map, "overview/wrap/resource/overviews/<图>.txt")`；数值也在 `rsx_map_info.overview_*` |
| `map_info.txt` | `rsx_map_get_info(map)` |
| `props_world/<bsp>_props_instances.csv` | `rsx_map_get_props(map, &props, &count)`，一行一个 `rsx_prop`，列一一对应（`has_stl` → `has_collision`） |
| `props/mdl/.../<模型>.stl`、`_d1.stl` | `rsx_map_get_model(map, prop.model_index)` 或 `rsx_map_find_model(map, prop.model)`：`detail0` / `detail1` 三角形，模型坐标、不乘 scale |
| `props_world/<bsp>_terrain_collision.stl` | `rsx_map_get_terrain(map, &tris, &count)`，世界坐标，空洞已去掉 |

文件路径查找不区分大小写，`/` 和 `\` 都行。`rsx_tri` 除了三个顶点还带 `contents`（三角形所在 BVH 叶子的 contents mask），STL 里没有这一项。

06 里的读数规则不变：道具下标 `leaf_dword & 0xFFFFFF`；第 31 位为 1 的实例用 detail 1（`detail1_count` 为 0 时用 detail 0），其余用 detail 0，`detail0_count` 为 0 就没有移动碰撞；节点包围盒用 `info->worldspawn_origin` 和 `info->node_bounds_step`。

不想改 navdemo 读文件的代码，也可以用 `rsx_map_dump(map, dir)` 把同样的目录写到磁盘，相当于一次调用代替 `export_map_collision.py`。

### 示例

```cpp
#include "rsxlib.h"

rsx_init_opts init{ sizeof(init) };
init.log = [](const char* text, void*) { fputs(text, stdout); };   // NULL = 不要日志
if (rsx_init(&init) != RSX_OK) { /* rsx_last_error() */ }

rsx_map_open_opts mo{ sizeof(mo) };
mo.flags = RSX_MAP_COLLISION_LUMPS_ONLY;   // 不要渲染用的 lump，省几百 MB
mo.paks_dir = "Z:\\Apex\\paks\\Win64";
mo.map = "mp_rr_olympus_mu3";     // 变体图同 06：mo.map = "mp_rr_canyonlands_hu_avt"; mo.server_pak = "mp_rr_canyonlands_hu_server_temp";
rsx_map* map = nullptr;
if (rsx_map_open(&mo, &map) != RSX_OK) { /* rsx_last_error() */ }

const rsx_map_info* info = rsx_map_get_info(map);

const void* nodes; uint64_t nodesSize;
rsx_map_get_lump(map, 0x12, &nodes, &nodesSize);

const rsx_prop* props; uint32_t propCount;
rsx_map_get_props(map, &props, &propCount);
for (uint32_t i = 0; i < propCount; i++)
{
    const rsx_prop& p = props[i];
    if (!p.in_bvh || p.model_index < 0)
        continue;

    const rsx_map_model* m = rsx_map_get_model(map, p.model_index);
    const bool d1 = (p.leaf_dword & 0x80000000u) && m->detail1_count;
    const rsx_tri* tris = d1 ? m->detail1 : m->detail0;
    uint32_t n = d1 ? m->detail1_count : m->detail0_count;   // == p.tris
    // 世界坐标 = p.origin + AngleMatrix(p.angles) × (p.scale × v)
}

const rsx_tri* terrain; uint32_t terrainCount;
rsx_map_get_terrain(map, &terrain, &terrainCount);

rsx_map_close(map);
rsx_shutdown();
```

`rsx_map_open_opts` 里没填的项和 `export_map_collision.py` 的默认值相同：客户端包 `<图>_client_perm,<图>_client_temp`，模型包 `<图>`，server 包 `<图>_server_temp`（不存在就跳过，`"none"` 表示不要），bsp 名从 lump 自动识别，地图包里缺的模型去 `common_mp,common,common_early` 里找（`""` 表示不找）。

和脚本有一处不同：共享包是按顺序**一个一个**加载的，缺的模型找齐就停。脚本一次把三个包全加载，`common.rpak` 解开后进程峰值内存到 4–5 GB；缺的模型常常都在 `common_mp` 里，这时 rsxlib 根本不会加载 `common.rpak`。同一个模型在几个共享包里都有时，rsxlib 用先找到的那个（脚本是后导出的覆盖前面的）；验证过的图上两者结果相同。

## 和 `export_map_collision.py` 的一致性

`rsx_map_open` 按脚本的六步做同样的事（加载、过滤、`.ent` 去 `\0`、`check_lumps`、sprp 和 BVH 遍历、共享包补模型、实例表、地形、map_info）。实例表和 map_info 的浮点数按 Python 的 `repr` / `round` / `:g` 格式写，所以 `rsx_map_dump` 的输出能和脚本逐字节比较：

| 图 | 文件数 | 结果 |
|---|---|---|
| `mp_rr_canyonlands_staging_mu1` | 721 | 全部逐字节相同（64 个 lump、655 个 STL、CSV、map_info） |
| `mp_rr_thunderdome` | 943 | 全部逐字节相同（含 overview） |
| `mp_rr_olympus_mu3` | 3013 | 全部逐字节相同（466427 行的实例表、2944 个 STL） |
| `mp_rr_divided_moon_mu1` | 2946 | 全部逐字节相同（含 224 MB 的地形 STL：4490513 个三角形，去掉 257329 个空洞；overview） |

（2026-11-19，`Z:\Apex\paks\Win64`。）比较时两边都要用打了补丁的 pak，见下面「补丁」。

耗时（这台机器，pak 在网络盘上）：训练场约 50 秒，`mp_rr_olympus_mu3` 80–110 秒，`mp_rr_divided_moon_mu1` 约 90 秒，大部分花在加载 `common.rpak` 上（这几张图都有一两个模型只在 `common.rpak` 里）。

内存：

- 打开期间进程峰值约 4.5–5 GB（同样是 `common.rpak`）。`rsx_map_open` 返回时 pak 已卸载。
- 打开的 map：`mp_rr_olympus_mu3` 进程工作集 811 MB，其中 449 MB 是全部 66 个客户端 lump。navdemo 只要碰撞的话设 `RSX_MAP_COLLISION_LUMPS_ONLY`，只留 `0003 000E 000F 0010–0016 0023`，工作集降到 399 MB；这时 `rsx_map_dump` 的 `client/` 也只有这些 lump（`.ent` 保留），其余文件不变。
- `RSX_MAP_NO_TERRAIN`：不解地形（调用方自己解 `0015`/`0016`，navdemo 就是），`rsx_map_get_terrain` 返回 0 个，`rsx_map_dump` 不写 `_terrain_collision.stl`。`mp_rr_divided_moon_mu1` 省约 180 MB 内存、225 MB 磁盘。
- 同一进程里把训练场开关 6 次，关闭后的工作集 66 → 85 → 107 → 118 → 130 → 137 MB，每次的增量在变小（19、22、11、12、7 MB），像是堆没还给系统，不像线性泄漏。要频繁换图又在意内存的话，可以把 rsxlib 放到单独的进程里。

## 裁剪（API 2，`crop_spheres`）

`rsx_map_open_opts` 的 `crop_spheres` / `crop_sphere_count`（每个球 `x y z r`，即 playlist 的 `cull_entity_spawn_circle`）让 `rsx_map_open` 做 `crop_map_collision.py` 对导出目录做的事：

1. 世界 BVH（`0012`）里，盒子（放大一个 bounds step）碰不到任何球的子节点改成 `NO_CHILD`，其余字节不动；
2. 实例表只留摆放后的模型盒子碰到球的实例，加上裁剪后的 BVH 还引用的实例（每行的值和整图导出的一样）；
3. `props/` 只留保留下来的 BVH 实例用到的模型；
4. 多一个 `cull.txt`（bsp、worldspawn origin / decodeScale、`sphere` 行、`nodes pruned N`）。脚本最后那行的三角形计数不写，rsxlib 不解 BVH 叶子；navdemo 只读 `sphere` 行。地形 STL 和脚本一样保持整图。

区别在**顺序**：脚本是先整图导出再裁，`common.rpak` 在整图那一步就加载了；rsxlib 先裁 BVH、再只为保留下来的实例去共享包找模型。

| 图（球数） | 剪掉的子节点 | 保留的实例 / 全部 | 和「整图导出 + `crop_map_collision.py`」比较 | 耗时 / 峰值（裁剪） | 整图 |
|---|---|---|---|---|---|
| 训练场（2 个测试球） | 5425 | 7680 / 10957 | 633 个文件全部相同 | 10 s / 0.6 GB，没加载 `common.rpak` | 66 s / 4.5 GB |
| `mp_rr_divided_moon_mu1`（production、the core） | 25886 | 45301 / 378122 | 1391 个文件全部相同（含地形 STL） | 27 s / 1.6 GB，没加载 `common.rpak` | 约 90 s / 约 5 GB |
| `mp_rr_olympus_mu3`（labs、estates） | 51213 | 124468 / 466427 | 1695 个文件全部相同 | 73 s / 5.0 GB：球里有个 `caustic_mug.rmdl` 只在 `common.rpak` | 80–110 s / 约 5 GB |

（2026-11-20，`Z:\Apex\paks\Win64`；比较时 `cull.txt` 除最后一行外相同，脚本的 `*.csv.full` 备份不算。）

理论上会不一样的只有一种情况：保留下来的实例不在 BVH 里，它的模型只在共享包里，且只被球外的实例引用。脚本整图导出时加载了这个模型，rsxlib 没加载，于是这一行的 `has_stl`（以及它是按盒子还是按原点判断要不要保留）可能不同。这类行没有碰撞，navdemo 不用；上面三张图都没出现。

旧调用方：`size` 等于 API 1 的结构体大小（`RSX_MAP_OPEN_OPTS_V1_SIZE`）照样接受，等于不裁剪。

## 通用接口

- `rsx_load(paths, n, whitelist)`：加载任意 rpak（和 rsx.exe 一样自动套 `(NN)` 补丁）。`whitelist` 同 `--loadwhitelist`，模型碰撞需要 `mdl_,asqd`。
- `rsx_asset_count` / `rsx_asset_get` / `rsx_asset_find`：资源列表（等于 `--list csv`）。`rsx_asset_find` 接受资源名（不区分大小写和斜杠方向，和引擎的哈希一样）或 `"0x..."` GUID。
- `rsx_wrap_read`：wrap 文件的原始内容（已解压，必要时从 starpak 读），文本文件去掉末尾 `\0`，和 rsx.exe 导出的字节相同。
- `rsx_asset_render`：在内存里"导出"，返回 rsx.exe（`-exportfullpaths`）会写的文件和内容。支持 `wrap`、`stgs`（`.json`）、`stlt`（`.csv`/`.json` 树）、`wepn`（`.txt`）、`rson`、`dtbl`（`.csv`）、`mdl_`（`.stl` / `_d1.stl`）。在 `common.rpak` 上对 stgs/stlt/wepn/rson/dtbl 共 24803 个文件、在训练场地图包上对 710 个模型 STL 做过比较，和 rsx.exe 逐字节相同。
- `rsx_model_collision(guid, detail, ...)`：单个模型的碰撞三角形（模型坐标）。
- `rsx_asset_export(guid, dir, format, deps)`：其他类型（纹理、模型 cast/smd、音频……）走 rsx.exe 原来的导出代码写到磁盘，`format` 同 `--exportformat`。

## 补丁

RSX 只有在 pak 路径带目录时才会去同目录找 `patch_master.rpak`，从而用 `foo(NN).rpak` 代替 `foo.rpak`。只传 `foo.rpak` 这样的裸文件名（在 paks 目录下运行）会**加载没打补丁的基础包**，而且不报错。rsxlib 总是用完整路径，所以总是打补丁。

`export_map_collision.py` 和 `export_weapon_scripts.py` 之前就是在 paks 目录下传裸文件名，导出的是没打补丁的数据。2026-11-19 已改成传完整路径。之前导出的 `collision_maps\`、`weapon_scripts\` 如果图或 `common` 有 `(NN)` 补丁，需要重导。

## 测试程序

```bat
rem 打开地图并写出 collision_maps 布局（--repeat N：同一进程里开关 N 次，打印内存；--collision-lumps：RSX_MAP_COLLISION_LUMPS_ONLY；--no-terrain：RSX_MAP_NO_TERRAIN；
rem --crop x,y,z,r（可重复）：裁剪；--v1：按 API 1 的结构体大小调用）
bin\Release_Lib\rsxlib_test.exe map Z:\Apex\paks\Win64 mp_rr_canyonlands_staging_mu1 out\staging
bin\Release_Lib\rsxlib_test.exe map Z:\Apex\paks\Win64 mp_rr_divided_moon_mu1 out\moon --crop -32590,-3912,4235,15000 --crop -11563,19157,7802,8000
rem 把这些类型的资源全部 rsx_asset_render 到目录
bin\Release_Lib\rsxlib_test.exe render out\render stgs,stlt,wepn,rson,dtbl Z:\Apex\paks\Win64\common.rpak
rem 资源数量、单个 wrap 文件、走 rsx.exe 导出代码、所有模型的碰撞三角数
bin\Release_Lib\rsxlib_test.exe list <pak>...
bin\Release_Lib\rsxlib_test.exe wrap maps/<bsp>.bsp.0012.bsp_lump.client out\0012.bin <pak>...
bin\Release_Lib\rsxlib_test.exe export out\export mdl/industrial/zipline_arm.rmdl stl_respawn_physics Z:\Apex\paks\Win64\common_mp.rpak
bin\Release_Lib\rsxlib_test.exe models <pak>...
```

设置环境变量 `RSXLIB_QUIET=1` 可以关掉 RSX 的日志。和脚本的输出比较：`python -I tools\compare_exports.py <脚本输出> <rsx_map_dump 输出>`。

## 没做的

- `cull.txt` 里脚本的三角形计数（要解全部 BVH 叶子）。
- 这一版游戏的 pak 里没有任何 `_server_temp` 包（以后也不会有），`server_temp/` 那部分（`.nm` 等）没能用真实数据核对，逻辑是照脚本移植的。`.ent` 改从 `<图>_client_temp` 取（`client/wrap/maps/`），训练场上和脚本逐字节相同（726 个文件）。

## navdemo 怎么用的

navdemo（`F:\code\TheiaDecrypt\navdemo`，README「从 pak 直接取图」）配置 `paksDir` 后，地图列表直接来自 pak。第一次打开某张图（或 pak 更新后）它用 `LoadLibrary` 加载 `rsxlib.dll`，`rsx_map_open`（`COLLISION_LUMPS_ONLY | NO_TERRAIN`，有场地球时加 `crop_spheres`）再 `rsx_map_dump` 到 `navdemo\cache\paks\<图>\`，写一个戳记（各 pak 的大小和时间、裁剪球），然后按原来的方式读这个目录；没有官方导航网格就自动烘焙到 `cache\baked\<图>\`。之后打开只读缓存。
- 球来自配置 `"playlists"`（`playlists_r5.txt`）：每个有 `map_location` 的 playlist，`is_using_cull_circle_ents 1` 时取它的 `cull_entity_spawn_circle`。`navcli import --playlists` 只导 playlist 用到的图，游戏更新后跑一次。
- DLL 是 API 1 时 navdemo 退回到整图导入、加载时裁剪。
- debainstd 上用 wine 跑 Windows 版 `navcli.exe` + `rsxlib.dll`（README「Linux」），结果和本机逐字节相同。
- 预览、GUI、bridge 都不在 DLL 里用。
