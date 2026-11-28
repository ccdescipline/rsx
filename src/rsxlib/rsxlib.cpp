// rsxlib.dll: init, pak loading, asset queries, in-memory export. See rsxlib.h / docs/08-rsxlib.md.
#include <pch.h>

#if defined(RSX_LIB)
#include <rsxlib/rsxlib_internal.h>

#include <core/filehandling/load.h>
#include <core/filehandling/export.h>
#include <core/cache/cachedb.h>
#include <core/render/dx.h>
#include <core/version.h>
#include <game/rtech/cpakfile.h>
#include <game/rtech/assets/wrap.h>
#include <game/rtech/assets/rson.h>
#include <game/rtech/assets/datatable.h>
#include <game/rtech/assets/weapon_definition.h>
#include <game/rtech/utils/bvh/bvh.h>
#include <thirdparty/imgui/misc/imgui_utility.h>

extern CDXParentHandler* g_dxHandler;
extern std::atomic<uint32_t> g_maxConcurrentThreadCount;

//
// state
//
namespace
{
	std::recursive_mutex s_apiMutex;
	bool s_initialized = false;
	bool s_typesRegistered = false;
	bool s_comInitialized = false;

	std::atomic<rsx_log_fn> s_logFn = nullptr;
	std::atomic<void*> s_logUser = nullptr;

	thread_local std::string s_lastError;

	// rsx_asset_info::container, per container (CAsset::GetContainerFileName returns by value)
	std::unordered_map<const void*, std::string> s_containerNames;
}

void RsxLib_LogV(const char* fmt, va_list args)
{
	const rsx_log_fn fn = s_logFn.load();
	if (!fn)
		return;

	va_list copy;
	va_copy(copy, args);
	const int len = std::vsnprintf(nullptr, 0, fmt, copy);
	va_end(copy);

	if (len < 0)
		return;

	std::string text(static_cast<size_t>(len) + 1, '\0');
	std::vsnprintf(text.data(), text.size(), fmt, args);
	text.resize(static_cast<size_t>(len));

	fn(text.c_str(), s_logUser.load());
}

namespace rsxlib
{
	std::recursive_mutex& ApiMutex()
	{
		return s_apiMutex;
	}

	bool IsInitialized()
	{
		return s_initialized;
	}

	rsx_status Fail(const rsx_status status, const char* const fmt, ...)
	{
		va_list args;
		va_start(args, fmt);

		va_list copy;
		va_copy(copy, args);
		const int len = std::vsnprintf(nullptr, 0, fmt, copy);
		va_end(copy);

		if (len >= 0)
		{
			s_lastError.assign(static_cast<size_t>(len) + 1, '\0');
			std::vsnprintf(s_lastError.data(), s_lastError.size(), fmt, args);
			s_lastError.resize(static_cast<size_t>(len));
		}
		else
			s_lastError = "error";

		va_end(args);

		Log("rsxlib: %s\n", s_lastError.c_str());
		return status;
	}

	void ClearError()
	{
		s_lastError.clear();
	}

	std::string ForwardSlashes(const std::string_view path)
	{
		std::string out(path);
		std::replace(out.begin(), out.end(), '\\', '/');
		return out;
	}

	std::string NormalizeName(const std::string_view name)
	{
		std::string out = ForwardSlashes(name);
		for (char& c : out)
			c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		return out;
	}

	void* AllocCopy(const void* const data, const size_t size)
	{
		void* const out = malloc(size ? size : 1);
		if (out && size)
			memcpy(out, data, size);
		return out;
	}

	void UnloadPaks()
	{
		s_containerNames.clear();

		if (!g_dxHandler)
			return;

		// render.cpp: clears the (unused) ui selection and g_assetData
		ClearLoadState();
		g_assetData.FreeLogMessages();
	}

	static std::unordered_set<uint32_t> ParseTypeList(const char* const list)
	{
		std::unordered_set<uint32_t> types;

		std::istringstream ss;
		ss.str(list);

		for (std::string entry; std::getline(ss, entry, ',');)
		{
			// same rule as --loadwhitelist: up to 4 characters, missing ones are NUL
			entry.erase(std::remove_if(entry.begin(), entry.end(), [](const char c) { return isspace(static_cast<unsigned char>(c)); }), entry.end());
			if (entry.empty() || entry.length() > 4)
				continue;

			uint32_t fourCC = 0;
			for (size_t i = 0; i < entry.length(); i++)
				fourCC |= static_cast<uint32_t>(static_cast<unsigned char>(entry[i])) << (8 * i);

			types.insert(fourCC);
		}

		return types;
	}

	rsx_status LoadPaks(const std::vector<std::string>& paths, const char* const typeWhitelist)
	{
		UnloadPaks();

		for (const std::string& path : paths)
		{
			if (!std::filesystem::exists(path))
				return Fail(RSX_E_NOT_FOUND, "file not found: %s", path.c_str());
		}

		const std::unordered_set<uint32_t> types = typeWhitelist ? ParseTypeList(typeWhitelist) : std::unordered_set<uint32_t>();

		for (auto& [fourCC, binding] : g_assetData.m_assetTypeBindings)
			binding._loadAssetType = !typeWhitelist || types.contains(fourCC);

		// load + post-load on this thread, no CLI handling (core/filehandling/load.cpp)
		Bridge_HandleLoad(paths);

		if (g_assetData.m_numFailedContainerLoads > 0)
		{
			const uint32_t failed = g_assetData.m_numFailedContainerLoads;
			UnloadPaks();
			return Fail(RSX_E_LOAD_FAILED, "%u file(s) failed to load (see the rsx log)", failed);
		}

		for (const auto& lookup : g_assetData.v_assets)
		{
			const void* const container = lookup.m_asset->GetContainerFile();
			if (!s_containerNames.contains(container))
				s_containerNames.emplace(container, lookup.m_asset->GetContainerFileName());
		}

		return RSX_OK;
	}

	bool ReadWrapExport(CAsset* const asset, std::string& relPath, std::string& data)
	{
		if (asset->GetAssetType() != TYPE_WRAP)
			return false;

		CPakAsset* const pakAsset = static_cast<CPakAsset*>(asset);
		if (!pakAsset->hasExtraData())
			return false;

		const WrapAsset* const wrapAsset = reinterpret_cast<WrapAsset*>(pakAsset->extraData());

		// ExportWrapAsset writes the parsed bsp (render geometry OBJ) for these, not the file
		if (wrapAsset->type == VPKFileType_e::BSP)
			return false;

		uint64_t size = 0;
		const std::unique_ptr<char[]> buffer = GetWrapAssetData(asset, &size);

		if (!buffer || size == 0)
			return false;

		if (wrapAsset->type == VPKFileType_e::TEXT && buffer[size - 1] == '\0')
			size--;

		relPath = ForwardSlashes(g_rsxSettings.useOrigScriptExportExtensions ? asset->GetAssetName() : Wrap_GetPathWithSwappedExtensions(wrapAsset, asset->GetAssetName()));
		data.assign(buffer.get(), size);

		return true;
	}

	std::string RsxTrisToSTL(const rsx_tri* const tris, const size_t count, const bool zeroNormals)
	{
		std::vector<Triangle> converted(count);
		for (size_t i = 0; i < count; i++)
		{
			const rsx_tri& r = tris[i];
			converted[i] = Triangle{ Vector(r.a[0], r.a[1], r.a[2]), Vector(r.b[0], r.b[1], r.b[2]), Vector(r.c[0], r.c[1], r.c[2]), r.contents };
		}

		return CollisionModel_t::BuildSTL(converted.data(), converted.size(), zeroNormals);
	}

	static void ToRsxTris(const CollisionModel_t& model, std::vector<rsx_tri>& out)
	{
		std::vector<Triangle> tris;
		model.GetTriangles(tris);

		out.resize(tris.size());
		for (size_t i = 0; i < tris.size(); i++)
		{
			const Triangle& t = tris[i];
			rsx_tri& r = out[i];

			r.a[0] = t.a.x; r.a[1] = t.a.y; r.a[2] = t.a.z;
			r.b[0] = t.b.x; r.b[1] = t.b.y; r.b[2] = t.b.z;
			r.c[0] = t.c.x; r.c[1] = t.c.y; r.c[2] = t.c.z;
			r.contents = t.flags;
		}
	}

	bool GetModelCollision(CAsset* const asset, ModelCollision_t& out)
	{
		if (asset->GetAssetType() != TYPE_MODEL)
			return false;

		ModelPhysicsDetails_t phys;
		if (!Model_GetRespawnPhysics(asset, phys))
			return false;

		out.merged = phys.merged;
		ToRsxTris(phys.detail[0], out.detail[0]);
		ToRsxTris(phys.detail[1], out.detail[1]);

		return true;
	}
}

using namespace rsxlib;

//
// init / shutdown
//
RSXLIB_API uint32_t rsx_api_version(void)
{
	return RSXLIB_API_VERSION;
}

RSXLIB_API const char* rsx_version(void)
{
	return VERSION_STRING;
}

RSXLIB_API const char* rsx_last_error(void)
{
	return s_lastError.c_str();
}

RSXLIB_API void rsx_free(void* const p)
{
	free(p);
}

RSXLIB_API rsx_status rsx_init(const rsx_init_opts* const opts)
{
	std::lock_guard lock(ApiMutex());
	ClearError();

	if (opts && opts->size != sizeof(rsx_init_opts))
		return Fail(RSX_E_INVALID_ARG, "rsx_init_opts.size is %u, expected %u", opts->size, static_cast<uint32_t>(sizeof(rsx_init_opts)));

	s_logUser = opts ? opts->log_user : nullptr;
	s_logFn = opts ? opts->log : nullptr;

	if (!s_initialized)
	{
		// DirectXTex (texture export) needs COM on the exporting thread; RPC_E_CHANGED_MODE (host uses STA) is fine
		s_comInitialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));

		g_maxConcurrentThreadCount = CThread::GetConCurrentThreads();

		// the rsx.exe -nogui defaults (no flags given), except full export paths like the export tools use
		g_rsxSettings.SetExportDirectory(std::filesystem::current_path() / EXPORT_DIRECTORY_NAME);
		g_rsxSettings.exportMaterialTextures = false;
		g_rsxSettings.exportPathsFull = true;
		g_rsxSettings.exportAssetDeps = false;
		g_rsxSettings.exportRigSequences = false;
		g_rsxSettings.exportModelSkin = false;
		g_rsxSettings.exportModelMatsTruncated = false;
		g_rsxSettings.exportQCIFiles = false;
		g_rsxSettings.disableCachedNames = true;

		if (opts && opts->cache_db_path && *opts->cache_db_path)
		{
			g_cacheDBManager.LoadFromFile(opts->cache_db_path);
			g_rsxSettings.disableCachedNames = false;
		}

		if (!s_typesRegistered)
		{
			RegisterAssetTypeBindings(nullptr);
			s_typesRegistered = true;
		}

		g_dxHandler = new CDXParentHandler(NULL);
		g_pImGuiHandler->SetNoImGui(true);

		s_initialized = true;
	}

	if (opts && opts->parse_threads)
		UtilsConfig->parseThreadCount = std::clamp(opts->parse_threads, 1u, CThread::GetConCurrentThreads());

	return RSX_OK;
}

RSXLIB_API void rsx_shutdown(void)
{
	std::lock_guard lock(ApiMutex());
	ClearError();

	if (!s_initialized)
		return;

	UnloadPaks();

	delete g_dxHandler;
	g_dxHandler = nullptr;

	g_cacheDBManager.Clear();

	if (s_comInitialized)
		CoUninitialize();
	s_comInitialized = false;

	s_logFn = nullptr;
	s_logUser = nullptr;
	s_initialized = false;
}

//
// loading
//
RSXLIB_API rsx_status rsx_load(const char* const* const paths, const uint32_t count, const char* const type_whitelist)
{
	RSXLIB_REQUIRE_INIT();

	if (!paths || count == 0)
		return Fail(RSX_E_INVALID_ARG, "rsx_load: no paths");

	std::vector<std::string> pathList;
	for (uint32_t i = 0; i < count; i++)
	{
		if (!paths[i])
			return Fail(RSX_E_INVALID_ARG, "rsx_load: path %u is NULL", i);

		pathList.emplace_back(paths[i]);
	}

	return LoadPaks(pathList, type_whitelist);
}

RSXLIB_API void rsx_unload(void)
{
	std::lock_guard lock(ApiMutex());
	ClearError();

	if (s_initialized)
		UnloadPaks();
}

//
// assets
//
static void FillAssetInfo(CAsset* const asset, rsx_asset_info* const out)
{
	memset(out, 0, sizeof(*out));

	out->guid = asset->GetAssetGUID();
	out->type = asset->GetAssetType();
	for (int i = 0; i < 4; i++)
	{
		const char c = static_cast<char>((out->type >> (8 * i)) & 0xFF);
		if (!c)
			break;
		out->type_str[i] = c;
	}

	out->version = static_cast<uint32_t>(asset->GetAssetVersion().majorVer);
	out->name = asset->GetAssetName().c_str();

	const auto it = s_containerNames.find(asset->GetContainerFile());
	out->container = it != s_containerNames.end() ? it->second.c_str() : "";
}

RSXLIB_API uint32_t rsx_asset_count(void)
{
	std::lock_guard lock(ApiMutex());
	return s_initialized ? static_cast<uint32_t>(g_assetData.v_assets.size()) : 0u;
}

RSXLIB_API rsx_status rsx_asset_get(const uint32_t index, rsx_asset_info* const out)
{
	RSXLIB_REQUIRE_INIT();

	if (!out)
		return Fail(RSX_E_INVALID_ARG, "rsx_asset_get: out is NULL");

	if (index >= g_assetData.v_assets.size())
		return Fail(RSX_E_NOT_FOUND, "rsx_asset_get: index %u out of range (%zu assets)", index, g_assetData.v_assets.size());

	FillAssetInfo(g_assetData.v_assets[index].m_asset, out);
	return RSX_OK;
}

static int64_t FindAssetIndex(const char* const nameOrGuid)
{
	const auto& assets = g_assetData.v_assets;

	auto indexOfGuid = [&assets](const uint64_t guid) -> int64_t
		{
			const auto it = std::ranges::find(assets, guid, &CGlobalAssetData::AssetLookup_t::m_guid);
			return it != assets.end() ? static_cast<int64_t>(it - assets.begin()) : -1;
		};

	if ((nameOrGuid[0] == '0') && (nameOrGuid[1] == 'x' || nameOrGuid[1] == 'X') && nameOrGuid[2])
	{
		char* end = nullptr;
		const uint64_t guid = strtoull(nameOrGuid + 2, &end, 16);

		if (end && *end == '\0')
			return indexOfGuid(guid);
	}

	// the engine's name hash ignores case and treats '\' as '/'
	const std::string name(nameOrGuid);
	if (const int64_t idx = indexOfGuid(RTech::StringToGuid(name.c_str())); idx >= 0)
		return idx;

	// assets whose guid is not the hash of their displayed name
	const std::string wanted = NormalizeName(name);
	for (size_t i = 0; i < assets.size(); i++)
	{
		if (NormalizeName(assets[i].m_asset->GetAssetName()) == wanted)
			return static_cast<int64_t>(i);
	}

	return -1;
}

RSXLIB_API rsx_status rsx_asset_find(const char* const name_or_guid, rsx_asset_info* const out, uint32_t* const index_out)
{
	RSXLIB_REQUIRE_INIT();

	if (!name_or_guid || !*name_or_guid)
		return Fail(RSX_E_INVALID_ARG, "rsx_asset_find: empty name");

	const int64_t idx = FindAssetIndex(name_or_guid);
	if (idx < 0)
		return Fail(RSX_E_NOT_FOUND, "asset not found: %s", name_or_guid);

	if (out)
		FillAssetInfo(g_assetData.v_assets[static_cast<size_t>(idx)].m_asset, out);

	if (index_out)
		*index_out = static_cast<uint32_t>(idx);

	return RSX_OK;
}

static CAsset* FindAssetOrFail(const uint64_t guid, rsx_status& status)
{
	CAsset* const asset = g_assetData.FindAssetByGUID(guid);
	status = asset ? RSX_OK : Fail(RSX_E_NOT_FOUND, "no loaded asset with guid 0x%llX", guid);
	return asset;
}

RSXLIB_API rsx_status rsx_wrap_read(const uint64_t guid, void** const out_data, uint64_t* const out_size)
{
	RSXLIB_REQUIRE_INIT();

	if (!out_data || !out_size)
		return Fail(RSX_E_INVALID_ARG, "rsx_wrap_read: NULL output");

	*out_data = nullptr;
	*out_size = 0;

	rsx_status status;
	CAsset* const asset = FindAssetOrFail(guid, status);
	if (!asset)
		return status;

	if (asset->GetAssetType() != TYPE_WRAP)
		return Fail(RSX_E_UNSUPPORTED, "0x%llX (%s) is not a wrap asset", guid, asset->GetAssetName().c_str());

	CPakAsset* const pakAsset = static_cast<CPakAsset*>(asset);
	if (!pakAsset->hasExtraData())
		return Fail(RSX_E_DECODE_FAILED, "wrap asset %s was not loaded (type whitelist?)", asset->GetAssetName().c_str());

	const WrapAsset* const wrapAsset = reinterpret_cast<WrapAsset*>(pakAsset->extraData());

	uint64_t size = 0;
	const std::unique_ptr<char[]> buffer = GetWrapAssetData(asset, &size);
	if (!buffer)
		return Fail(RSX_E_DECODE_FAILED, "could not read wrap asset %s", asset->GetAssetName().c_str());

	if (wrapAsset->type == VPKFileType_e::TEXT && size > 0 && buffer[size - 1] == '\0')
		size--;

	*out_data = AllocCopy(buffer.get(), size);
	if (!*out_data)
		return Fail(RSX_E_DECODE_FAILED, "out of memory (%llu bytes)", size);

	*out_size = size;
	return RSX_OK;
}

//
// in-memory export
//
struct rsx_files
{
	std::vector<std::string> paths;
	std::vector<std::string> data;
	std::vector<rsx_file> files;

	void Add(std::string path, std::string contents)
	{
		paths.emplace_back(ForwardSlashes(path));
		data.emplace_back(std::move(contents));
	}

	void Finish()
	{
		files.resize(paths.size());
		for (size_t i = 0; i < paths.size(); i++)
			files[i] = { paths[i].c_str(), data[i].data(), data[i].size() };
	}
};

// <parent of asset name>/<file name with ext>, the -exportfullpaths layout of most exporters
static std::string FullExportPath(const std::string& assetName, const char* const ext)
{
	std::filesystem::path path(assetName);
	path.replace_extension(ext);
	return path.string();
}

static void AppendSTL(rsx_files& files, const std::string& path, const std::vector<rsx_tri>& tris)
{
	files.Add(path, RsxTrisToSTL(tris.data(), tris.size(), false));
}

static rsx_status RenderAsset(CAsset* const asset, rsx_files& files)
{
	const std::string& name = asset->GetAssetName();
	CPakAsset* const pakAsset = static_cast<CPakAsset*>(asset);

	if (asset->GetAssetContainerType() != CAsset::ContainerType::PAK)
		return Fail(RSX_E_UNSUPPORTED, "%s: only rpak assets can be rendered", name.c_str());

	const uint32_t type = asset->GetAssetType();

	if (type != TYPE_MODEL && !pakAsset->hasExtraData() && type != TYPE_WEAPON)
		return Fail(RSX_E_DECODE_FAILED, "%s was not loaded (type whitelist?)", name.c_str());

	switch (type)
	{
	case TYPE_WRAP:
	{
		std::string path, data;
		if (!ReadWrapExport(asset, path, data))
			return Fail(RSX_E_DECODE_FAILED, "%s: could not read the wrapped file (bsp headers are not supported)", name.c_str());

		files.Add("wrap/" + path, std::move(data));
		return RSX_OK;
	}
	case TYPE_SETTINGS:
	{
		std::string text;
		if (!RenderSettingsAsset(pakAsset, text))
			return Fail(RSX_E_DECODE_FAILED, "%s: settings asset could not be rendered", name.c_str());

		files.Add(FullExportPath(name, ".json"), std::move(text));
		return RSX_OK;
	}
	case TYPE_WEAPON:
	{
		const WepnAssetHeader_v1_t* const header = reinterpret_cast<const WepnAssetHeader_v1_t*>(pakAsset->header());
		files.Add(FullExportPath(name, ".txt"), R_GetWeaponDefinitionAsString(header->rootKey, ""));
		return RSX_OK;
	}
	case TYPE_RSON:
	{
		const RSONAsset* const rsonAsset = pakAsset->extraData<const RSONAsset* const>();
		files.Add(FullExportPath(name, ".rson"), rsonAsset->rawText);
		return RSX_OK;
	}
	case TYPE_DATATABLE:
	{
		const DatatableAsset* const dtblAsset = pakAsset->extraData<const DatatableAsset* const>();

		std::ostringstream out;
		WriteDatatableCSV(dtblAsset, out);

		files.Add(FullExportPath(name, ".csv"), out.str());
		return RSX_OK;
	}
	case TYPE_SETTINGS_LAYOUT:
	{
		std::vector<std::pair<std::string, std::string>> layoutFiles;
		if (!SettingsLayout_RenderFiles(asset, layoutFiles))
			return Fail(RSX_E_DECODE_FAILED, "%s: settings layout could not be rendered", name.c_str());

		for (auto& [path, data] : layoutFiles)
			files.Add(path, std::move(data));
		return RSX_OK;
	}
	case TYPE_MODEL:
	{
		ModelCollision_t coll;
		if (!GetModelCollision(asset, coll))
			return Fail(RSX_E_NOT_FOUND, "%s has no respawn physics collision (or was not post-loaded, whitelist needs mdl_,asqd)", name.c_str());

		const std::filesystem::path modelPath(name);
		const std::string base = (modelPath.parent_path() / modelPath.stem()).string();

		if (coll.merged || !coll.detail[0].empty())
			AppendSTL(files, base + ".stl", coll.detail[0]);
		if (!coll.merged && !coll.detail[1].empty())
			AppendSTL(files, base + "_d1.stl", coll.detail[1]);
		return RSX_OK;
	}
	default:
		return Fail(RSX_E_UNSUPPORTED, "%s: rsx_asset_render does not support this type, use rsx_asset_export", name.c_str());
	}
}

RSXLIB_API rsx_status rsx_asset_render(const uint64_t guid, rsx_files** const out)
{
	RSXLIB_REQUIRE_INIT();

	if (!out)
		return Fail(RSX_E_INVALID_ARG, "rsx_asset_render: out is NULL");

	*out = nullptr;

	rsx_status status;
	CAsset* const asset = FindAssetOrFail(guid, status);
	if (!asset)
		return status;

	std::unique_ptr<rsx_files> files = std::make_unique<rsx_files>();
	status = RenderAsset(asset, *files);
	if (status != RSX_OK)
		return status;

	files->Finish();
	*out = files.release();
	return RSX_OK;
}

RSXLIB_API uint32_t rsx_files_count(const rsx_files* const files)
{
	return files ? static_cast<uint32_t>(files->files.size()) : 0u;
}

RSXLIB_API const rsx_file* rsx_files_get(const rsx_files* const files, const uint32_t index)
{
	return files && index < files->files.size() ? &files->files[index] : nullptr;
}

RSXLIB_API void rsx_files_free(rsx_files* const files)
{
	delete files;
}

// Lowercase and drop everything but letters/digits, so "stl_respawn_physics" matches "STL (Respawn Physics)" (load.cpp)
static std::string NormalizeFormatName(const char* const name)
{
	std::string out;
	for (const char* c = name; *c; ++c)
	{
		if (isalnum(static_cast<unsigned char>(*c)))
			out += static_cast<char>(tolower(static_cast<unsigned char>(*c)));
	}
	return out;
}

RSXLIB_API rsx_status rsx_asset_export(const uint64_t guid, const char* const out_dir, const char* const format, const int with_dependencies)
{
	RSXLIB_REQUIRE_INIT();

	if (!out_dir || !*out_dir)
		return Fail(RSX_E_INVALID_ARG, "rsx_asset_export: no output directory");

	rsx_status status;
	CAsset* const asset = FindAssetOrFail(guid, status);
	if (!asset)
		return status;

	auto bindingIt = g_assetData.m_assetTypeBindings.find(asset->GetAssetType());
	if (bindingIt == g_assetData.m_assetTypeBindings.end() || !bindingIt->second.e.exportFunc)
		return Fail(RSX_E_UNSUPPORTED, "%s: no exporter for this asset type", asset->GetAssetName().c_str());

	AssetTypeBinding_t& binding = bindingIt->second;
	if (!binding._loadAssetType)
		return Fail(RSX_E_UNSUPPORTED, "%s: type %s was not loaded (rsx_load type whitelist)", asset->GetAssetName().c_str(), binding.name);

	const int prevSetting = binding.e.exportSetting;

	if (format && *format)
	{
		int setting = -1;
		const std::string wanted = NormalizeFormatName(format);

		for (size_t i = 0; binding.e.exportSettingArr && i < binding.e.exportSettingArrSize; i++)
		{
			if (NormalizeFormatName(binding.e.exportSettingArr[i]) == wanted)
				setting = static_cast<int>(i);
		}

		if (setting < 0)
		{
			char* end = nullptr;
			const long idx = strtol(format, &end, 10);
			if (end && *end == '\0' && idx >= 0 && static_cast<size_t>(idx) < binding.e.exportSettingArrSize)
				setting = static_cast<int>(idx);
		}

		if (setting < 0)
			return Fail(RSX_E_INVALID_ARG, "%s: unknown export format \"%s\"", asset->GetAssetName().c_str(), format);

		binding.e.exportSetting = setting;
	}

	// strip trailing separators: some exporters compute relative paths from the directory string length
	std::string dir(out_dir);
	while (dir.length() > 1 && (dir.back() == '/' || dir.back() == '\\'))
		dir.pop_back();

	const std::filesystem::path prevDir = g_rsxSettings.GetExportDirectory();
	g_rsxSettings.SetExportDirectory(dir);

	// COM for DirectXTex on this thread (texture exports)
	const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));

	// HandlePakAssetExportList never runs its tasks in BUILD_NOGUI builds, the "export all" path does
	std::vector<CGlobalAssetData::AssetLookup_t> list{ { asset->GetAssetGUID(), asset } };
	asset->SetExportedStatus(false);
	HandleExportAllPakAssets(&list, with_dependencies != 0);

	if (comInit)
		CoUninitialize();

	g_rsxSettings.SetExportDirectory(prevDir);
	binding.e.exportSetting = prevSetting;

	if (!asset->GetExportedStatus())
		return Fail(RSX_E_IO, "%s: export failed or wrote nothing", asset->GetAssetName().c_str());

	return RSX_OK;
}

//
// model collision
//
RSXLIB_API rsx_status rsx_model_collision(const uint64_t guid, const uint32_t detail, rsx_tri** const tris_out, uint32_t* const count_out, uint32_t* const flags_out)
{
	RSXLIB_REQUIRE_INIT();

	if (!tris_out || !count_out || detail > 1)
		return Fail(RSX_E_INVALID_ARG, "rsx_model_collision: NULL output or detail > 1");

	*tris_out = nullptr;
	*count_out = 0;
	if (flags_out)
		*flags_out = 0;

	rsx_status status;
	CAsset* const asset = FindAssetOrFail(guid, status);
	if (!asset)
		return status;

	if (asset->GetAssetType() != TYPE_MODEL)
		return Fail(RSX_E_UNSUPPORTED, "0x%llX (%s) is not a model", guid, asset->GetAssetName().c_str());

	ModelCollision_t coll;
	if (!GetModelCollision(asset, coll))
		return RSX_OK; // no collision: count 0

	uint32_t flags = coll.merged ? RSX_COLL_MERGED : 0u;
	const std::vector<rsx_tri>* tris = &coll.detail[detail];

	if (detail == 1 && tris->empty())
	{
		tris = &coll.detail[0];
		flags |= RSX_COLL_SAME_AS_DETAIL0;
	}

	if (!tris->empty())
	{
		*tris_out = static_cast<rsx_tri*>(AllocCopy(tris->data(), tris->size() * sizeof(rsx_tri)));
		if (!*tris_out)
			return Fail(RSX_E_DECODE_FAILED, "out of memory");
	}

	*count_out = static_cast<uint32_t>(tris->size());
	if (flags_out)
		*flags_out = flags;

	return RSX_OK;
}

#endif // RSX_LIB
