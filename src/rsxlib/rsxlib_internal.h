#pragma once

// Shared between rsxlib.cpp (core, assets) and rsxlib_map.cpp (map collision). RSX_LIB builds only.
#if defined(RSX_LIB)

#include <rsxlib/rsxlib.h>

class CAsset;
class CPakAsset;
class CCommandLine;
class WrapAsset;
struct WepnData_v1_t;
class DatatableAsset;

// RSX functions that have no header declaration
void RegisterAssetTypeBindings(const CCommandLine* const cli);                                          // core/main.cpp
void ClearLoadState();                                                                                  // core/render.cpp
std::unique_ptr<char[]> GetWrapAssetData(CAsset* const asset, uint64_t* outSize);                      // wrap.cpp
std::string Wrap_GetPathWithSwappedExtensions(const WrapAsset* const wrapAsset, const std::string& origAssetName); // wrap.cpp
bool RenderSettingsAsset(CPakAsset* const asset, std::string& stringStream);                           // settings.cpp
std::string R_GetWeaponDefinitionAsString(const WepnData_v1_t* const key, const std::string& indentStr); // weapon_definition.cpp
void WriteDatatableCSV(const DatatableAsset* const dtblAsset, std::ostream& out);                      // datatable.cpp
bool SettingsLayout_RenderFiles(CAsset* const asset, std::vector<std::pair<std::string, std::string>>& files); // settings_layout.cpp

// entry point prologue for functions returning rsx_status
#define RSXLIB_REQUIRE_INIT() \
	std::lock_guard apiLock(rsxlib::ApiMutex()); \
	rsxlib::ClearError(); \
	if (!rsxlib::IsInitialized()) \
		return rsxlib::Fail(RSX_E_NOT_INITIALIZED, "rsx_init has not been called")

namespace rsxlib
{
	constexpr uint32_t TYPE_WRAP = 'parw';
	constexpr uint32_t TYPE_MODEL = '_ldm';
	constexpr uint32_t TYPE_SETTINGS = 'sgts';
	constexpr uint32_t TYPE_SETTINGS_LAYOUT = 'tlts';
	constexpr uint32_t TYPE_WEAPON = 'npew';
	constexpr uint32_t TYPE_RSON = 'nosr';
	constexpr uint32_t TYPE_DATATABLE = 'lbtd';

	// Every rsx_* entry point except the rsx_map query functions holds this.
	std::recursive_mutex& ApiMutex();
	bool IsInitialized();

	// Sets the calling thread's rsx_last_error() and returns status.
	rsx_status Fail(rsx_status status, const char* fmt, ...);
	void ClearError();

	// Loaded pak set (caller holds ApiMutex). LoadPaks replaces the current set.
	rsx_status LoadPaks(const std::vector<std::string>& paths, const char* typeWhitelist);
	void UnloadPaks();

	// lowercase, '\\' -> '/' (for case / slash insensitive lookups)
	std::string NormalizeName(std::string_view name);
	// '\\' -> '/'
	std::string ForwardSlashes(std::string_view path);

	// A wrap asset the way rsx.exe's wrap export writes it: path below <exportdir>/wrap/ ('/' separated)
	// and the bytes (text files without their trailing NUL). False when the data can't be read or the
	// asset is a bsp header (that export writes OBJ render geometry, not the file).
	bool ReadWrapExport(CAsset* const asset, std::string& relPath, std::string& data);

	// malloc'd copy for rsx_free
	void* AllocCopy(const void* data, size_t size);

	// binary STL bytes, same writer as rsx.exe's STL export (zeroNormals: tools/bvh_decode.py write_stl)
	std::string RsxTrisToSTL(const rsx_tri* tris, size_t count, bool zeroNormals);

	// Respawn physics of a model asset as rsx_tri lists; returns false when there is none.
	struct ModelCollision_t
	{
		std::vector<rsx_tri> detail[2]; // detail[1] empty: no own detail 1 part
		bool merged = false;
	};
	bool GetModelCollision(CAsset* const asset, ModelCollision_t& out);
}

#endif
