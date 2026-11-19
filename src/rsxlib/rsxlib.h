/*
 * rsxlib - RSX (reSource Xtractor) as an in-process DLL.
 *
 * Reads Apex rpaks directly, so a tool such as navdemo can take map collision, scripts and other
 * assets from the paks in memory instead of running rsx.exe and reading the exported files back.
 *
 * Plain C interface; this header does not include any RSX header. Link rsxlib.lib, ship rsxlib.dll.
 * Built by the Release_Lib|x64 configuration of src/rsx.vcxproj (bin\Release_Lib\).
 *
 * Lifetime:  rsx_init -> (rsx_load ... | rsx_map_open ... rsx_map_close) -> rsx_shutdown
 *
 * Threading: RSX keeps its loaded paks in one global, so a process has at most one loaded pak set.
 * Every function except the rsx_map_get_* / rsx_map_find_* / rsx_map_file_* queries takes a global
 * lock; calls from several threads are serialized, not run in parallel. An open rsx_map owns its data
 * and does not depend on the loaded pak set: its query functions are lock-free and can be used from
 * any thread while other rsxlib calls run.
 *
 * Memory: buffers returned through an out pointer named *_out / out_data are allocated by the DLL
 * and released with rsx_free (or the matching *_free function). Pointers returned by rsx_map_*
 * functions belong to the map and stay valid until rsx_map_close. Strings in rsx_asset_info stay
 * valid until the next rsx_load / rsx_unload / rsx_map_open / rsx_shutdown.
 *
 * Errors: functions return RSX_OK (0) on success; rsx_last_error() then describes the last failure
 * on the calling thread.
 *
 * Docs: docs/08-rsxlib.md
 */
#ifndef RSXLIB_H
#define RSXLIB_H

#include <stddef.h>
#include <stdint.h>

#if defined(RSXLIB_BUILD)
#define RSXLIB_API __declspec(dllexport)
#else
#define RSXLIB_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped when a struct layout or a function signature changes.
   2: rsx_map_open_opts crop_spheres / crop_sphere_count (callers built against 1 keep working: size check). */
#define RSXLIB_API_VERSION 2

typedef enum rsx_status
{
	RSX_OK = 0,
	RSX_E_INVALID_ARG = 1,     /* NULL / malformed argument, wrong struct size */
	RSX_E_NOT_INITIALIZED = 2, /* rsx_init was not called (or rsx_shutdown already was) */
	RSX_E_NOT_FOUND = 3,       /* asset, pak, lump or file does not exist */
	RSX_E_LOAD_FAILED = 4,     /* a pak could not be loaded */
	RSX_E_DECODE_FAILED = 5,   /* data exists but could not be read / decompressed / parsed */
	RSX_E_UNSUPPORTED = 6,     /* asset type or version this function cannot handle */
	RSX_E_IO = 7,              /* writing to disk failed (rsx_map_dump, rsx_asset_export) */
	RSX_E_BAD_DATA = 8         /* data failed a sanity check (e.g. worldspawn bounds, missing sprp) */
} rsx_status;

/* ---------------------------------------------------------------------------------------------- */
/* Init / shutdown                                                                                */
/* ---------------------------------------------------------------------------------------------- */

/* text: one RSX log message (usually ends with '\n'). Called on whatever thread RSX logs from. */
typedef void (*rsx_log_fn)(const char* text, void* user);

typedef struct rsx_init_opts
{
	uint32_t size;             /* sizeof(rsx_init_opts) */
	uint32_t parse_threads;    /* threads for pak parsing/post-load; 0 = half the hardware threads (RSX default) */
	rsx_log_fn log;            /* NULL = RSX log output is discarded */
	void* log_user;
	const char* cache_db_path; /* rsx_cache_db.bin for asset names; NULL = not used (same as rsx.exe -nocachedb,
	                              which is what the export tools use) */
} rsx_init_opts;

RSXLIB_API uint32_t rsx_api_version(void);   /* RSXLIB_API_VERSION the DLL was built with */
RSXLIB_API const char* rsx_version(void);    /* RSX version string */

RSXLIB_API rsx_status rsx_init(const rsx_init_opts* opts); /* opts may be NULL */
RSXLIB_API void rsx_shutdown(void);                        /* unloads everything; call before FreeLibrary */

RSXLIB_API const char* rsx_last_error(void); /* never NULL; "" when there was no error on this thread */
RSXLIB_API void rsx_free(void* p);           /* free a buffer returned by rsxlib; NULL is fine */

/* ---------------------------------------------------------------------------------------------- */
/* Pak loading                                                                                    */
/* ---------------------------------------------------------------------------------------------- */

/* Replaces the loaded set with these files (rpak/mbnk/mdl/bpk/vpk, or directories = every file in it),
   blocks until loading and post-load are done. Like rsx.exe, "foo.rpak" is loaded as its newest
   "foo(NN).rpak" patch when patch_master.rpak sits in the same directory.
   type_whitelist: comma-separated asset types to load ("wrap,mdl_,asqd,Ptch"), NULL = all types
   (same as --loadwhitelist; model collision needs "mdl_,asqd"). */
RSXLIB_API rsx_status rsx_load(const char* const* paths, uint32_t count, const char* type_whitelist);
RSXLIB_API void rsx_unload(void);

/* ---------------------------------------------------------------------------------------------- */
/* Assets                                                                                         */
/* ---------------------------------------------------------------------------------------------- */

typedef struct rsx_asset_info
{
	uint64_t guid;
	uint32_t type;         /* fourcc as RSX stores it, e.g. 'mdl_' -> bytes "mdl_" in type_str */
	char type_str[8];      /* NUL-terminated, as in --loadwhitelist: "mdl_", "wrap", "wepn", "stgs", ... */
	uint32_t version;      /* asset version (major) */
	const char* name;      /* asset name as RSX lists it (rsx --list), e.g. "mdl\\foo\\bar.rmdl" */
	const char* container; /* file the asset came from, e.g. "common.rpak" */
} rsx_asset_info;

RSXLIB_API uint32_t rsx_asset_count(void);
RSXLIB_API rsx_status rsx_asset_get(uint32_t index, rsx_asset_info* out);

/* name_or_guid: an asset name (case and '/' vs '\\' do not matter, same hash as the engine)
   or a GUID written as "0x..." hex. index_out may be NULL. */
RSXLIB_API rsx_status rsx_asset_find(const char* name_or_guid, rsx_asset_info* out, uint32_t* index_out);

/* Raw contents of a wrap (wrapped file) asset: scripts, .ent, .nm, overviews, bsp lumps, ...
   Decompressed, read from the starpak when streamed. Text files (.txt .nut .gnut .res .ent) lose the
   trailing NUL, exactly like rsx.exe's wrap export. Release *out_data with rsx_free. */
RSXLIB_API rsx_status rsx_wrap_read(uint64_t guid, void** out_data, uint64_t* out_size);

/* One file of an in-memory export. */
typedef struct rsx_file
{
	const char* path; /* relative, '/' separated */
	const void* data;
	uint64_t size;
} rsx_file;

typedef struct rsx_files rsx_files;

/* In-memory export: the files rsx.exe would write for this asset (relative to the export dir,
   -exportfullpaths layout), with the same bytes. Supported types:
     wrap  -> the wrapped file (bsp headers are not supported)
     stgs  -> <name>.json            wepn  -> <name>.txt          rson -> <name>.rson
     dtbl  -> <name>.csv             stlt  -> <name>.csv/.json tree (one pair per sub-layout)
     mdl_  -> <name>.stl / <name>_d1.stl (respawn physics, the collision export the tools use)
   Other types: RSX_E_UNSUPPORTED (use rsx_asset_export). Free the result with rsx_files_free. */
RSXLIB_API rsx_status rsx_asset_render(uint64_t guid, rsx_files** out);
RSXLIB_API uint32_t rsx_files_count(const rsx_files* files);
RSXLIB_API const rsx_file* rsx_files_get(const rsx_files* files, uint32_t index);
RSXLIB_API void rsx_files_free(rsx_files* files);

/* Fallback for every type: run RSX's normal exporter for one asset into out_dir.
   format: export format name or index as in rsx.exe --exportformat ("stl_respawn_physics", "cast", "1"),
   NULL = the type's default. with_dependencies != 0 also exports the assets it depends on. */
RSXLIB_API rsx_status rsx_asset_export(uint64_t guid, const char* out_dir, const char* format, int with_dependencies);

/* ---------------------------------------------------------------------------------------------- */
/* Collision geometry                                                                             */
/* ---------------------------------------------------------------------------------------------- */

typedef struct rsx_tri
{
	float a[3];
	float b[3];
	float c[3];
	uint32_t contents; /* contents mask of the BVH leaf the triangle came from (CONTENTS_* bits) */
} rsx_tri;

/* Respawn physics (BVH) collision of a loaded mdl_ asset, model space, unscaled - the triangles of
   rsx.exe's "STL (Respawn Physics)" export. detail: 0 or 1. The engine traces a static prop against
   one detail level only; when the model has no separate detail 1 part, detail 1 returns the detail 0
   triangles and sets RSX_COLL_SAME_AS_DETAIL0. A model without collision returns RSX_OK, count 0.
   Release *tris_out with rsx_free. flags_out may be NULL. */
#define RSX_COLL_SAME_AS_DETAIL0 0x1u /* detail 1 requested, model has no own detail 1 part */
#define RSX_COLL_MERGED          0x2u /* old header without detail parts: all parts merged into detail 0 */
RSXLIB_API rsx_status rsx_model_collision(uint64_t guid, uint32_t detail, rsx_tri** tris_out, uint32_t* count_out, uint32_t* flags_out);

/* ---------------------------------------------------------------------------------------------- */
/* Map collision (what tools/export_map_collision.py produces for navdemo, in memory)             */
/* ---------------------------------------------------------------------------------------------- */

typedef struct rsx_map rsx_map;

#define RSX_MAP_KEEP_LOADED 0x1u /* leave the map's paks loaded after rsx_map_open (default: unload,
                                    the map keeps its own copy of everything) */
#define RSX_MAP_COLLISION_LUMPS_ONLY 0x2u /* keep only the lumps collision needs (0003 000E 000F 0010-0016 0023)
                                             instead of every client lump: mp_rr_olympus_mu3 109 MB instead of 449 MB.
                                             rsx_map_dump then writes only those lumps under client/ (the client .ent
                                             files stay) */
#define RSX_MAP_NO_TERRAIN 0x4u /* do not decode the heightfield terrain (callers that decode lumps 0015 / 0016
                                   themselves): rsx_map_get_terrain returns 0 triangles, terrain_tri_count and
                                   terrain_hole_tri_count are 0, rsx_map_dump writes no _terrain_collision.stl.
                                   mp_rr_divided_moon_mu1: ~180 MB less memory, 225 MB less on disk */

typedef struct rsx_map_open_opts
{
	uint32_t size;           /* sizeof(rsx_map_open_opts) */
	uint32_t flags;          /* RSX_MAP_* */
	const char* paks_dir;    /* Apex paks\Win64 directory (with patch_master.rpak) */
	const char* map;         /* map pak stem, e.g. "mp_rr_canyonlands_staging_mu1" */
	/* optional, NULL = the export_map_collision.py default: */
	const char* client_paks; /* comma list, default "<map>_client_perm,<map>_client_temp" */
	const char* map_pak;     /* pak with the map's models, default "<map>" */
	const char* server_pak;  /* default "<map>_server_temp" (skipped when it does not exist), "none" = skip */
	const char* bsp;         /* bsp name, default: detected from the client paks' lumps */
	const char* shared_paks; /* paks searched for BVH-referenced models missing from the map pak, loaded one at a
	                            time in this order until nothing is missing; default "common_mp,common,common_early",
	                            "" = none */
	/* API 2. Crop to spheres (playlist cull_entity_spawn_circle "<x, y, z> r"), what tools/crop_map_collision.py does
	   to an export: a worldspawn BVH node child whose box (+ one bounds step) misses every sphere becomes NO_CHILD
	   (lump 0012 rewritten, everything else kept, the terrain STL too: the whole map's), the props are the instances whose placed mesh box touches a sphere
	   plus those the cropped BVH still references, the models (props/) are those of the kept BVH-referenced instances,
	   and the files get cull.txt. Done before the shared paks are searched: only models the kept instances use are
	   looked for there, so common.rpak is often not loaded at all. Differs from export + crop only for kept instances
	   outside the BVH whose model is in a shared pak and referenced only outside the spheres (has_stl / box test). */
	const float* crop_spheres;  /* crop_sphere_count x {x, y, z, r}; NULL / 0 = whole map */
	uint32_t crop_sphere_count;
} rsx_map_open_opts;
/* sizeof(rsx_map_open_opts) of API 1 (no crop fields), still accepted */
#define RSX_MAP_OPEN_OPTS_V1_SIZE ((uint32_t)(sizeof(uint32_t) * 2 + sizeof(const char*) * 7))

typedef struct rsx_map_info
{
	const char* map;                 /* map pak stem */
	const char* bsp;                 /* bsp name (lump file names use this, it can differ from map) */
	uint32_t sprp_version;
	float worldspawn_origin[3];      /* worldspawn BVH origin (dmodel 0) */
	float worldspawn_decode_scale;   /* dmodel 0 decodeScale */
	float node_bounds_step;          /* decodeScale * 65536: node bound / packed vert = origin + q * step */
	uint32_t worldspawn_vert_index;  /* dmodel 0 vertIndex */
	uint32_t worldspawn_bvh_flags;   /* dmodel 0 flags, bit 0: verts are the packed int16 lump 0014 */
	uint32_t heightfield_count;      /* entries in lump 0015 */
	uint32_t has_overview;           /* resource/overviews/<map pak>.txt exists and has pos_x, pos_y and scale
	                                    (minimap image <-> world: x = pos_x + px * scale, y = pos_y - py * scale) */
	float overview_pos_x;
	float overview_pos_y;
	float overview_scale;
	uint32_t prop_count;             /* sprp instances (cropped: the kept ones, rsx_map_get_props) */
	uint32_t bvh_prop_count;         /* instances the worldspawn BVH references (cropped: of the kept ones) */
	uint32_t model_count;            /* models with collision data in this map (rsx_map_get_model) */
	uint32_t terrain_tri_count;      /* heightfield triangles (holes left out) */
	uint32_t terrain_hole_tri_count; /* heightfield triangles that are holes (not in rsx_map_get_terrain) */
} rsx_map_info;

/* One sprp instance - one row of <bsp>_props_instances.csv. */
typedef struct rsx_prop
{
	uint32_t index;          /* sprp index (BVH leaf dword & 0xFFFFFF) */
	const char* model;       /* model name as written in sprp, e.g. "mdl/IMC_base/foo.rmdl" */
	int32_t model_index;     /* rsx_map_get_model index, -1 = no collision data for this model */
	float origin[3];
	float angles[3];         /* pitch yaw roll, degrees (Source AngleMatrix) */
	float scale;             /* 0 in the lump is returned as 1 */
	uint8_t solid;
	uint8_t flags;
	uint8_t in_bvh;          /* referenced by the worldspawn BVH (child type 9) */
	uint8_t has_collision;   /* CSV has_stl: movement collision mesh exists (rule below) */
	uint32_t contents;       /* BVH contents mask of the reference, 0 when !in_bvh */
	uint32_t leaf_dword;     /* raw BVH leaf dword, 0 when !in_bvh. bit 31: prop always uses detail 1 */
	uint32_t tris;           /* movement collision triangle count, 0 when !in_bvh */
	float bounds_err;        /* placed mesh bounds vs BVH node bounds, < 0 when not checked */
} rsx_prop;
/* Movement collision (what player movement traces, navdemo rule): leaf_dword bit 31 -> detail 1
   (detail 0 when the model has no own detail 1 part), otherwise detail 0. A model without a
   detail 0 part then has no movement collision. */

typedef struct rsx_map_model
{
	const char* name;      /* model name (RSX asset name, '/' separated), e.g. "mdl/imc_base/foo.rmdl" */
	const rsx_tri* detail0;
	uint32_t detail0_count; /* 0 = model has no detail 0 part */
	const rsx_tri* detail1;
	uint32_t detail1_count; /* 0 = no own detail 1 part: use detail 0 */
	uint32_t from_shared;   /* 1 = found in a shared pak (common*), not in the map pak */
} rsx_map_model;

/* Loads the map's paks, copies everything below into the returned map, then unloads the paks
   (unless RSX_MAP_KEEP_LOADED). Replaces any pak set loaded with rsx_load. Close with rsx_map_close. */
RSXLIB_API rsx_status rsx_map_open(const rsx_map_open_opts* opts, rsx_map** out);
RSXLIB_API void rsx_map_close(rsx_map* map);

RSXLIB_API const rsx_map_info* rsx_map_get_info(const rsx_map* map);

/* BSP lump of the map's bsp, same bytes as <bsp>.bsp.<LLLL>.client.bsp_lump. */
RSXLIB_API rsx_status rsx_map_get_lump(const rsx_map* map, uint32_t lump_id, const void** data, uint64_t* size);

/* Every sprp instance, index order (cropped: the kept ones). */
RSXLIB_API rsx_status rsx_map_get_props(const rsx_map* map, const rsx_prop** props, uint32_t* count);

/* Collision of every model a BVH-referenced prop uses (the STLs under props/). */
RSXLIB_API uint32_t rsx_map_model_count(const rsx_map* map);
RSXLIB_API const rsx_map_model* rsx_map_get_model(const rsx_map* map, uint32_t index);
RSXLIB_API const rsx_map_model* rsx_map_find_model(const rsx_map* map, const char* name); /* case / slash insensitive, NULL if none */

/* Worldspawn heightfield terrain (child type 10, lumps 0015/0016), world space, holes left out.
   count 0 for maps without heightfields. */
RSXLIB_API rsx_status rsx_map_get_terrain(const rsx_map* map, const rsx_tri** tris, uint32_t* count);

/* Raw wrapped files exported for navdemo, path = path below the export root, '/' separated:
     client/wrap/maps/<bsp>.bsp.<LLLL>.client.bsp_lump   every lump in the client paks
     client/wrap/maps/<map>_<script|spawn|snd|fx|env>.ent the map's entities (in <map>_client_temp, same files as
                                                          server_temp's; current builds ship no _server_temp)
     server_temp/wrap/...                                 everything in <map>_server_temp (.ent, navmesh .nm, ...)
     overview/wrap/resource/overviews/<map>.txt           minimap overview, when the map has one
     cull.txt                                             cropped (crop_spheres): bsp, worldspawn origin / decodeScale,
                                                          "sphere x y z r" lines, "nodes pruned N" (crop_map_collision.py's
                                                          lines; its triangle counts are left out) */
RSXLIB_API uint32_t rsx_map_file_count(const rsx_map* map);
RSXLIB_API const rsx_file* rsx_map_get_file(const rsx_map* map, uint32_t index);
RSXLIB_API const rsx_file* rsx_map_find_file(const rsx_map* map, const char* path); /* case / slash insensitive */

/* Writes the collision_maps\<map>\ layout of export_map_collision.py (client/, server_temp/, overview/,
   props/, props_world/<bsp>_props_instances.csv and _terrain_collision.stl, map_info.txt) to out_dir. */
RSXLIB_API rsx_status rsx_map_dump(const rsx_map* map, const char* out_dir);

#ifdef __cplusplus
}
#endif

#endif /* RSXLIB_H */
