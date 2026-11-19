// rsxlib_test: uses rsxlib.dll the way an outside program (navdemo) would - only rsxlib.h + rsxlib.lib.
//
//   rsxlib_test map <paks_dir> <map> <out_dir> [--repeat N] [--keep] [--collision-lumps] [--no-terrain] [--crop x,y,z,r]... [--v1]
//                                                                        rsx_map_open + rsx_map_dump (collision_maps layout)
//   rsxlib_test render <out_dir> <types> <pak>...                        rsx_asset_render every asset of these types
//   rsxlib_test list <pak>...                                            asset count + per-type counts
//   rsxlib_test wrap <name|0xguid> <out_file> <pak>...                   rsx_wrap_read one wrapped file
//   rsxlib_test export <out_dir> <name|0xguid> <format|-> <pak>...       rsx_asset_export (rsx.exe exporter, any type)
//   rsxlib_test models <pak>...                                          rsx_model_collision of every model
#include "../rsxlib.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

static void LogToStdout(const char* const text, void* const user)
{
	(void)user;
	fputs(text, stdout);
}

// working set / peak working set in MB
static void PrintMemory(const char* const label)
{
	PROCESS_MEMORY_COUNTERS pmc{};
	pmc.cb = sizeof(pmc);
	if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
		printf("%s: working set %.0f MB, peak %.0f MB\n", label, pmc.WorkingSetSize / 1048576.0, pmc.PeakWorkingSetSize / 1048576.0);
}

static int Usage()
{
	fputs("usage:\n"
		"  rsxlib_test map <paks_dir> <map> <out_dir> [--repeat N] [--keep] [--collision-lumps] [--no-terrain]\n"
		"                  [--crop x,y,z,r]... [--v1]\n"
		"  rsxlib_test render <out_dir> <types> <pak>...\n"
		"  rsxlib_test list <pak>...\n"
		"  rsxlib_test wrap <name|0xguid> <out_file> <pak>...\n"
		"  rsxlib_test export <out_dir> <name|0xguid> <format|-> <pak>...\n"
		"  rsxlib_test models <pak>...\n", stderr);
	return 2;
}

static int Check(const rsx_status status, const char* const what)
{
	if (status == RSX_OK)
		return 0;

	fprintf(stderr, "%s failed (%d): %s\n", what, static_cast<int>(status), rsx_last_error());
	return 1;
}

static bool WriteBytes(const std::filesystem::path& path, const void* const data, const size_t size)
{
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	std::ofstream out(path, std::ios::binary);
	out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
	return !out.fail();
}

static int RunMap(int argc, char** argv)
{
	if (argc < 5)
		return Usage();

	int repeat = 1;
	uint32_t flags = 0;
	std::vector<float> crop; // --crop x,y,z,r (repeatable)
	bool v1 = false;         // --v1: pass the API 1 struct size (compatibility check)
	for (int i = 5; i < argc; i++)
	{
		if (!strcmp(argv[i], "--repeat") && i + 1 < argc)
			repeat = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--keep"))
			flags |= RSX_MAP_KEEP_LOADED;
		else if (!strcmp(argv[i], "--collision-lumps"))
			flags |= RSX_MAP_COLLISION_LUMPS_ONLY;
		else if (!strcmp(argv[i], "--no-terrain"))
			flags |= RSX_MAP_NO_TERRAIN;
		else if (!strcmp(argv[i], "--crop") && i + 1 < argc)
		{
			float s[4] = {};
			if (sscanf(argv[++i], "%f,%f,%f,%f", &s[0], &s[1], &s[2], &s[3]) != 4)
				return Usage();
			crop.insert(crop.end(), s, s + 4);
		}
		else if (!strcmp(argv[i], "--v1"))
			v1 = true;
	}
	const bool keep = (flags & RSX_MAP_KEEP_LOADED) != 0;

	for (int run = 0; run < repeat; run++)
	{
		rsx_map_open_opts opts{};
		opts.size = v1 ? RSX_MAP_OPEN_OPTS_V1_SIZE : sizeof(opts);
		opts.paks_dir = argv[2];
		opts.map = argv[3];
		opts.flags = flags;
		opts.crop_spheres = crop.empty() ? nullptr : crop.data();
		opts.crop_sphere_count = static_cast<uint32_t>(crop.size() / 4);

		const auto start = std::chrono::steady_clock::now();

		rsx_map* map = nullptr;
		if (Check(rsx_map_open(&opts, &map), "rsx_map_open"))
			return 1;

		const rsx_map_info* const info = rsx_map_get_info(map);
		printf("[run %d] map %s bsp %s: %u props (%u in bvh), %u models, %u terrain tris, %u files, %.1f s\n", run, info->map, info->bsp,
			info->prop_count, info->bvh_prop_count, info->model_count, info->terrain_tri_count, rsx_map_file_count(map),
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

		// spot checks of the query functions
		const void* lump = nullptr;
		uint64_t lumpSize = 0;
		if (Check(rsx_map_get_lump(map, 0x12, &lump, &lumpSize), "rsx_map_get_lump(0012)"))
			return 1;

		const rsx_prop* props = nullptr;
		uint32_t propCount = 0;
		if (Check(rsx_map_get_props(map, &props, &propCount), "rsx_map_get_props"))
			return 1;

		uint32_t movementTris = 0;
		for (uint32_t i = 0; i < propCount; i++)
		{
			const rsx_prop& p = props[i];
			if (!p.in_bvh || p.model_index < 0)
				continue;

			// navdemo rule: bit 31 -> detail 1 (detail 0 when there is no own detail 1), else detail 0
			const rsx_map_model* const model = rsx_map_get_model(map, static_cast<uint32_t>(p.model_index));
			const bool detail1 = (p.leaf_dword & 0x80000000u) != 0;
			const uint32_t n = detail1 && model->detail1_count ? model->detail1_count : model->detail0_count;
			if (n != p.tris)
			{
				fprintf(stderr, "prop %u: tris %u but model %s gives %u\n", i, p.tris, model->name, n);
				return 1;
			}

			if (rsx_map_find_model(map, p.model) != model)
			{
				fprintf(stderr, "prop %u: rsx_map_find_model(%s) does not return model %d\n", i, p.model, p.model_index);
				return 1;
			}

			movementTris += n;
		}

		printf("[run %d] lump 0012: %llu bytes, movement collision: %u triangles\n", run, static_cast<unsigned long long>(lumpSize), movementTris);

		if (run == repeat - 1 && Check(rsx_map_dump(map, argv[4]), "rsx_map_dump"))
			return 1;

		PrintMemory(std::format("[run {}] map open", run).c_str());
		rsx_map_close(map);

		if (keep)
			printf("[run %d] paks still loaded: %u assets\n", run, rsx_asset_count());

		PrintMemory(std::format("[run {}] after rsx_map_close", run).c_str());
	}

	return 0;
}

static int LoadArgs(int first, int argc, char** argv, const char* const whitelist)
{
	std::vector<const char*> paths(argv + first, argv + argc);
	return Check(rsx_load(paths.data(), static_cast<uint32_t>(paths.size()), whitelist), "rsx_load");
}

static int RunRender(int argc, char** argv)
{
	if (argc < 5)
		return Usage();

	const std::string types = argv[3];
	// model collision needs asqd for model parsing
	const std::string whitelist = types + (types.find("mdl_") != std::string::npos ? ",asqd,Ptch" : ",Ptch");

	if (LoadArgs(4, argc, argv, whitelist.c_str()))
		return 1;

	const uint32_t count = rsx_asset_count();
	uint32_t rendered = 0, failed = 0;

	for (uint32_t i = 0; i < count; i++)
	{
		rsx_asset_info info{};
		if (Check(rsx_asset_get(i, &info), "rsx_asset_get"))
			return 1;

		if (types.find(info.type_str) == std::string::npos)
			continue;

		rsx_files* files = nullptr;
		if (rsx_asset_render(info.guid, &files) != RSX_OK)
		{
			failed++;
			continue;
		}

		for (uint32_t f = 0; f < rsx_files_count(files); f++)
		{
			const rsx_file* const file = rsx_files_get(files, f);
			WriteBytes(std::filesystem::path(argv[2]) / std::filesystem::path(file->path).make_preferred(), file->data, file->size);
		}

		rsx_files_free(files);
		rendered++;
	}

	printf("rendered %u assets (%u could not be rendered) to %s\n", rendered, failed, argv[2]);
	return 0;
}

static int RunList(int argc, char** argv)
{
	if (argc < 3 || LoadArgs(2, argc, argv, nullptr))
		return argc < 3 ? Usage() : 1;

	std::map<std::string, uint32_t> perType;
	const uint32_t count = rsx_asset_count();
	for (uint32_t i = 0; i < count; i++)
	{
		rsx_asset_info info{};
		rsx_asset_get(i, &info);
		perType[info.type_str]++;
	}

	printf("%u assets\n", count);
	for (const auto& [type, n] : perType)
		printf("  %-4s %u\n", type.c_str(), n);

	return 0;
}

static int RunExport(int argc, char** argv)
{
	// export <out_dir> <name|0xguid> <format|-> <pak>...   (all asset types loaded)
	if (argc < 6 || LoadArgs(5, argc, argv, nullptr))
		return argc < 6 ? Usage() : 1;

	rsx_asset_info info{};
	if (Check(rsx_asset_find(argv[3], &info, nullptr), "rsx_asset_find"))
		return 1;

	const char* const format = strcmp(argv[4], "-") ? argv[4] : nullptr;
	if (Check(rsx_asset_export(info.guid, argv[2], format, 0), "rsx_asset_export"))
		return 1;

	printf("exported %s (%s) to %s\n", info.name, info.type_str, argv[2]);
	return 0;
}

// detail 0 / 1 triangle counts of every model in the paks (rsx_model_collision)
static int RunModels(int argc, char** argv)
{
	if (argc < 3 || LoadArgs(2, argc, argv, "mdl_,asqd,Ptch"))
		return argc < 3 ? Usage() : 1;

	uint32_t models = 0, withCollision = 0, sameAsD0 = 0;
	uint64_t tris[2] = {};

	const uint32_t count = rsx_asset_count();
	for (uint32_t i = 0; i < count; i++)
	{
		rsx_asset_info info{};
		rsx_asset_get(i, &info);
		if (strcmp(info.type_str, "mdl_"))
			continue;

		models++;
		uint32_t n[2] = {}, flags = 0;
		for (uint32_t detail = 0; detail < 2; detail++)
		{
			rsx_tri* list = nullptr;
			if (Check(rsx_model_collision(info.guid, detail, &list, &n[detail], &flags), "rsx_model_collision"))
				return 1;
			rsx_free(list);
			tris[detail] += n[detail];
		}

		withCollision += (n[0] || n[1]) ? 1 : 0;
		sameAsD0 += (flags & RSX_COLL_SAME_AS_DETAIL0) ? 1 : 0;
	}

	printf("%u models, %u with collision (%u without own detail 1); triangles detail 0 %llu, detail 1 %llu\n", models, withCollision, sameAsD0,
		static_cast<unsigned long long>(tris[0]), static_cast<unsigned long long>(tris[1]));
	return 0;
}

static int RunWrap(int argc, char** argv)
{
	if (argc < 5 || LoadArgs(4, argc, argv, "wrap,Ptch"))
		return argc < 5 ? Usage() : 1;

	rsx_asset_info info{};
	if (Check(rsx_asset_find(argv[2], &info, nullptr), "rsx_asset_find"))
		return 1;

	void* data = nullptr;
	uint64_t size = 0;
	if (Check(rsx_wrap_read(info.guid, &data, &size), "rsx_wrap_read"))
		return 1;

	const bool ok = WriteBytes(argv[3], data, size);
	rsx_free(data);

	printf("%s (%s, 0x%llX): %llu bytes -> %s\n", info.name, info.container, static_cast<unsigned long long>(info.guid), static_cast<unsigned long long>(size), argv[3]);
	return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
	if (argc < 2)
		return Usage();

	if (rsx_api_version() != RSXLIB_API_VERSION)
	{
		fprintf(stderr, "rsxlib.dll api version %u, header %u\n", rsx_api_version(), RSXLIB_API_VERSION);
		return 1;
	}

	rsx_init_opts opts{};
	opts.size = sizeof(opts);
	opts.log = getenv("RSXLIB_QUIET") ? nullptr : LogToStdout;
	if (Check(rsx_init(&opts), "rsx_init"))
		return 1;

	printf("rsxlib %s (api %u)\n", rsx_version(), rsx_api_version());

	int rc = 2;
	if (!strcmp(argv[1], "map"))
		rc = RunMap(argc, argv);
	else if (!strcmp(argv[1], "render"))
		rc = RunRender(argc, argv);
	else if (!strcmp(argv[1], "list"))
		rc = RunList(argc, argv);
	else if (!strcmp(argv[1], "wrap"))
		rc = RunWrap(argc, argv);
	else if (!strcmp(argv[1], "export"))
		rc = RunExport(argc, argv);
	else if (!strcmp(argv[1], "models"))
		rc = RunModels(argc, argv);
	else
		Usage();

	rsx_shutdown();
	return rc;
}
