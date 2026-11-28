// rsxlib.dll: map collision for navdemo (rsx_map_*). In-memory port of tools/export_map_collision.py and
// tools/place_prop_collision.py; rsx_map_dump writes the same collision_maps\<map>\ files byte for byte.
#include <pch.h>

#if defined(RSX_LIB)
#include <rsxlib/rsxlib_internal.h>

#include <game/asset.h>
#include <game/rtech/utils/utils.h>
#include <game/rtech/utils/bvh/bvh.h>

#include <array>
#include <functional>

using namespace rsxlib;

namespace
{
	constexpr uint32_t LUMP_VERTEXES = 0x03;
	constexpr uint32_t LUMP_MODELS = 0x0E;
	constexpr uint32_t LUMP_CONTENTS_MASKS = 0x10;
	constexpr uint32_t LUMP_BVH_NODES = 0x12;
	constexpr uint32_t LUMP_BVH_LEAF_DATA = 0x13;
	constexpr uint32_t LUMP_HEIGHTFIELDS = 0x15;
	constexpr uint32_t LUMP_HEIGHTFIELD_HEIGHTS = 0x16;
	constexpr uint32_t LUMP_GAME_LUMP = 0x23;

	// export_map_collision.py NEEDED_LUMPS / COLLISION_LUMPS
	constexpr uint32_t s_neededLumps[] = { LUMP_MODELS, LUMP_CONTENTS_MASKS, LUMP_BVH_NODES, LUMP_BVH_LEAF_DATA, LUMP_GAME_LUMP };
	constexpr uint32_t s_collisionLumps[] = { 0x03, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16 };

	constexpr int CHILD_NODE = 0;
	constexpr int CHILD_BUNDLE = 3;
	constexpr int CHILD_STATIC_PROP = 9;

	constexpr uint32_t SPRP_ID = 0x73707270; // 'prps' on disk
	constexpr uint32_t LEAF_DETAIL1 = 0x80000000;
	constexpr uint32_t PROP_INDEX_MASK = 0x00FFFFFF; // engine StaticProp_Trace: dword & 0xFFFFFF

	enum eFileGroup : int
	{
		GROUP_OTHER = -1,
		GROUP_CLIENT,
		GROUP_SERVER,
		GROUP_MAP,
	};

	template <typename T>
	bool ReadAt(const std::string& buf, const size_t offset, T& value)
	{
		if (offset > buf.size() || buf.size() - offset < sizeof(T))
			return false;

		memcpy(&value, buf.data() + offset, sizeof(T));
		return true;
	}

	//
	// python formatting, so the dumped csv / map_info.txt match the tools' output
	//

	// repr(float)
	std::string PyRepr(const double v)
	{
		if (std::isnan(v))
			return "nan";
		if (std::isinf(v))
			return v > 0 ? "inf" : "-inf";

		char buf[64];
		const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific); // shortest round-trip digits
		std::string s(buf, res.ptr);

		const size_t ePos = s.find('e');
		std::string mantissa = s.substr(0, ePos);
		const int exp = atoi(s.c_str() + ePos + 1);

		const bool negative = mantissa[0] == '-';
		if (negative)
			mantissa.erase(0, 1);

		std::string digits;
		for (const char c : mantissa)
		{
			if (c != '.')
				digits += c;
		}

		std::string out;
		if (exp >= -4 && exp < 16)
		{
			const int decimalPoint = exp + 1;
			if (decimalPoint <= 0)
				out = "0." + std::string(static_cast<size_t>(-decimalPoint), '0') + digits;
			else if (static_cast<size_t>(decimalPoint) >= digits.size())
				out = digits + std::string(static_cast<size_t>(decimalPoint) - digits.size(), '0') + ".0";
			else
				out = digits.substr(0, static_cast<size_t>(decimalPoint)) + "." + digits.substr(static_cast<size_t>(decimalPoint));
		}
		else
		{
			out = digits.substr(0, 1);
			if (digits.size() > 1)
				out += "." + digits.substr(1);
			out += std::format("e{}{:02d}", exp < 0 ? '-' : '+', std::abs(exp));
		}

		return negative ? "-" + out : out;
	}

	// round(x, 2)
	double PyRound2(const double v)
	{
		const std::string s = std::format("{:.2f}", v);
		return strtod(s.c_str(), nullptr);
	}

	// format(x, "g")
	std::string PyFormatG(const double v)
	{
		return std::format("{:g}", v);
	}

	std::string StemNoPatch(const std::filesystem::path& file)
	{
		std::string stem = file.stem().string();
		if (const size_t paren = stem.find('('); paren != std::string::npos)
			stem.resize(paren);
		return NormalizeName(stem);
	}

	std::string StripRpak(std::string name)
	{
		if (name.size() > 5 && NormalizeName(name.substr(name.size() - 5)) == ".rpak")
			name.resize(name.size() - 5);
		return name;
	}

	std::vector<std::string> SplitList(const char* const list)
	{
		std::vector<std::string> out;
		std::istringstream ss;
		ss.str(list);

		for (std::string entry; std::getline(ss, entry, ',');)
		{
			const size_t begin = entry.find_first_not_of(" \t");
			const size_t end = entry.find_last_not_of(" \t");
			if (begin == std::string::npos)
				continue;
			out.emplace_back(StripRpak(entry.substr(begin, end - begin + 1)));
		}

		return out;
	}

	// export_map_collision.py patch_only: "<stem>(NN).rpak" files without their base pak
	std::vector<std::string> PatchOnly(const std::filesystem::path& paksDir, const std::string& stem)
	{
		std::vector<std::string> out;
		const std::string prefix = NormalizeName(stem) + "(";

		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(paksDir, ec))
		{
			const std::string name = entry.path().filename().string();
			const std::string lower = NormalizeName(name);
			if (lower.starts_with(prefix) && lower.ends_with(").rpak"))
				out.emplace_back(name);
		}

		return out;
	}

	struct SprpProp_t
	{
		uint16_t modelIndex;
		float origin[3];
		float angles[3];
		float scale;
		uint8_t solid;
		uint8_t flags;
	};

	struct PropRef_t
	{
		uint32_t dword;
		uint32_t contents;
		bool hasBounds;
		int16_t bounds[3][2]; // per axis min, max
	};

	// collision of one model the way the exported STLs exist on disk
	struct ModelFiles_t
	{
		bool found = false;      // asset found (map pak or shared)
		bool fromShared = false;
		bool hasD0 = false;      // <name>.stl written
		bool hasD1 = false;      // <name>_d1.stl written
		std::string assetName;   // '/' separated
		std::vector<rsx_tri> tris[2];
		// model-space box of the written STLs (crop_map_collision.py model_bbox), kept for every model, also the
		// ones whose triangles are not kept
		bool hasBox = false;
		double lo[3] = {}, hi[3] = {};
	};
}

struct rsx_map
{
	rsx_map_info info{};
	std::string mapName;
	std::string bspName;

	// raw wrapped files: client lumps, server_temp, overview
	std::vector<std::string> filePaths;
	std::vector<std::string> fileData;
	std::vector<rsx_file> files;
	std::unordered_map<std::string, uint32_t> fileIndex; // NormalizeName(path)
	int32_t lumpFile[256];

	std::vector<std::string> sprpNames;
	std::vector<rsx_prop> props;

	std::vector<std::string> modelNames;
	std::vector<std::vector<rsx_tri>> modelTris[2];
	std::vector<rsx_map_model> models;
	std::unordered_map<std::string, uint32_t> modelIndex; // NormalizeName(name)

	std::vector<rsx_tri> terrain;

	// map_info.txt values that are written as the tools write them
	std::vector<std::string> mapInfoLines;
	// csv bounds_err as python computed it (round(e, 2) as a double), NaN = empty; the csv itself is built by rsx_map_dump
	std::vector<double> boundsErr;

	rsx_map()
	{
		std::fill(std::begin(lumpFile), std::end(lumpFile), -1);
	}

	// later files with the same path replace earlier ones, as when rsx.exe exports both
	void AddFile(const std::string& path, std::string&& data)
	{
		const std::string key = NormalizeName(path);
		if (const auto it = fileIndex.find(key); it != fileIndex.end())
		{
			fileData[it->second] = std::move(data);
			return;
		}

		fileIndex.emplace(key, static_cast<uint32_t>(filePaths.size()));
		filePaths.emplace_back(path);
		fileData.emplace_back(std::move(data));
	}

	const std::string* Lump(const uint32_t id) const
	{
		return id < 256 && lumpFile[id] >= 0 ? &fileData[static_cast<size_t>(lumpFile[id])] : nullptr;
	}
};

namespace
{
	class CMapBuilder
	{
	public:
		CMapBuilder(const rsx_map_open_opts& opts, rsx_map& map) : m_opts(opts), m_map(map) {};

		rsx_status Build();

	private:
		rsx_status ResolvePaks();
		rsx_status LoadPhaseA();
		void ClassifyContainers();
		int GroupOf(CAsset* const asset) const;
		void CollectFiles();
		rsx_status FindBsp();
		rsx_status CheckLumps();
		rsx_status ParseProps();
		using RefFn = std::function<rsx_status(uint32_t dword, uint32_t contents, const int16_t (*bounds)[2])>;
		rsx_status WalkPropRefs(const std::string& nodes, const RefFn& onRef) const;
		rsx_status CropBvh();
		bool HitsCrop(const SprpProp_t& p) const;
		void ComputeKeep();
		bool Kept(const size_t pi) const { return m_crop.empty() || m_keep[pi]; }
		void CollectModels(bool sharedPhase, const std::vector<std::string>& wanted);
		rsx_status LoadShared();
		void BuildRows();
		void BuildTerrain();
		void BuildMapInfo();
		void KeepCollisionLumpsOnly();
		void FinishPointers();

		const rsx_map_open_opts& m_opts;
		rsx_map& m_map;

		std::filesystem::path m_paksDir;
		std::vector<std::string> m_clientStems;
		std::string m_mapPakStem;
		std::string m_serverStem; // empty: none
		std::vector<std::string> m_sharedStems;

		std::unordered_map<const void*, int> m_containerGroup;

		uint32_t m_sprpVersion = 0;
		std::vector<SprpProp_t> m_props;
		std::map<uint32_t, PropRef_t> m_refs; // prop index -> first BVH reference (bounds: last one with bounds)
		float m_origin[3] = {};
		double m_qscale = 0.0;

		// crop (opts crop_spheres): x y z r; the prop indices the cropped BVH references; kept instances
		std::vector<std::array<double, 4>> m_crop;
		std::unordered_set<uint32_t> m_cropRefs;
		std::vector<bool> m_keep;
		uint32_t m_cropPruned = 0;
		std::string m_uncroppedNodes; // lump 0012 before the crop: the terrain STL stays the whole map's, as crop_map_collision.py leaves it

		std::unordered_map<std::string, ModelFiles_t> m_modelFiles; // NormalizeName(sprp name)

		std::string m_overview[3]; // pos_x, pos_y, scale tokens
		bool m_hasOverview[3] = {};
		bool m_overviewFile = false;
	};

	rsx_status CMapBuilder::ResolvePaks()
	{
		m_paksDir = m_opts.paks_dir;
		const std::string m = StripRpak(m_opts.map);
		m_map.mapName = m;

		auto exists = [this](const std::string& stem) { return std::filesystem::exists(m_paksDir / (stem + ".rpak")); };

		m_clientStems = m_opts.client_paks ? SplitList(m_opts.client_paks) : std::vector<std::string>{ m + "_client_perm", m + "_client_temp" };

		std::string lost;
		for (const std::string& stem : m_clientStems)
		{
			if (exists(stem))
				continue;

			const std::vector<std::string> patches = PatchOnly(m_paksDir, stem);
			lost += std::format("{}{}.rpak not found{}", lost.empty() ? "" : "; ", stem, patches.empty() ? "" : " (only patch paks, not exportable on their own)");
		}

		if (!lost.empty())
			return Fail(RSX_E_NOT_FOUND, "missing client paks: %s. Pass client_paks / a variant map name (see docs/06)", lost.c_str());

		m_mapPakStem = m_opts.map_pak ? StripRpak(m_opts.map_pak) : m;
		if (!exists(m_mapPakStem))
			return Fail(RSX_E_NOT_FOUND, "no model pak %s.rpak (set map_pak)", m_mapPakStem.c_str());

		const std::string serverPak = m_opts.server_pak ? StripRpak(m_opts.server_pak) : m + "_server_temp";
		if (NormalizeName(serverPak) != "none" && exists(serverPak))
			m_serverStem = serverPak;
		else
			Log("rsxlib: no server_temp pak for %s: no .nm (the .ent files come from the client paks)\n", m.c_str());

		for (const std::string& stem : SplitList(m_opts.shared_paks ? m_opts.shared_paks : "common_mp,common,common_early"))
		{
			if (exists(stem))
				m_sharedStems.emplace_back(stem);
		}

		return RSX_OK;
	}

	void CMapBuilder::ClassifyContainers()
	{
		m_containerGroup.clear();

		std::unordered_map<std::string, int> stemGroup;
		for (const std::string& stem : m_clientStems)
			stemGroup.emplace(NormalizeName(stem), GROUP_CLIENT);
		if (!m_serverStem.empty())
			stemGroup.emplace(NormalizeName(m_serverStem), GROUP_SERVER);
		stemGroup.emplace(NormalizeName(m_mapPakStem), GROUP_MAP);

		for (CAssetContainer* const container : g_assetData.v_assetContainers)
		{
			const auto it = stemGroup.find(StemNoPatch(container->GetFilePath()));
			m_containerGroup.emplace(container, it != stemGroup.end() ? it->second : GROUP_OTHER);
		}
	}

	int CMapBuilder::GroupOf(CAsset* const asset) const
	{
		const auto it = m_containerGroup.find(asset->GetContainerFile());
		return it != m_containerGroup.end() ? it->second : GROUP_OTHER;
	}

	rsx_status CMapBuilder::LoadPhaseA()
	{
		std::vector<std::string> paths;
		for (const std::string& stem : m_clientStems)
			paths.emplace_back((m_paksDir / (stem + ".rpak")).string());
		if (!m_serverStem.empty())
			paths.emplace_back((m_paksDir / (m_serverStem + ".rpak")).string());
		paths.emplace_back((m_paksDir / (m_mapPakStem + ".rpak")).string());

		// wrap: lumps / server files / overview, mdl_ + asqd: model collision (model parsing needs asqd)
		if (const rsx_status status = LoadPaks(paths, "wrap,mdl_,asqd,Ptch"); status != RSX_OK)
			return status;

		ClassifyContainers();
		return RSX_OK;
	}

	// maps/<name>.ent directly in maps/ (not maps/spl/..., not the bsp lumps)
	static bool IsMapEntFile(const std::string& lowerName)
	{
		return lowerName.starts_with("maps/") && lowerName.find('/', 5) == std::string::npos && lowerName.ends_with(".ent");
	}

	// rsx.exe exports of steps 1-3: client "bsp_lump" and maps/*.ent wraps, every server_temp wrap, map pak "overviews" wraps.
	// The client_temp pak carries the same five .ent files (script/spawn/snd/fx/env) as server_temp, which newer builds
	// no longer ship.
	void CMapBuilder::CollectFiles()
	{
		for (const auto& lookup : g_assetData.v_assets)
		{
			CAsset* const asset = lookup.m_asset;
			if (asset->GetAssetType() != TYPE_WRAP)
				continue;

			const int group = GroupOf(asset);
			const std::string lowerName = NormalizeName(asset->GetAssetName());

			const char* prefix = nullptr;
			if (group == GROUP_CLIENT && (lowerName.find("bsp_lump") != std::string::npos || IsMapEntFile(lowerName)))
				prefix = "client/wrap/";
			else if (group == GROUP_SERVER)
				prefix = "server_temp/wrap/";
			else if (group == GROUP_MAP && lowerName.find("overviews") != std::string::npos)
				prefix = "overview/wrap/";

			if (!prefix)
				continue;

			std::string relPath, data;
			if (!ReadWrapExport(asset, relPath, data))
			{
				Log("rsxlib: could not read %s\n", asset->GetAssetName().c_str());
				continue;
			}

			// export_map_collision.py strips the string terminator(s) of the .ent files in server_temp/wrap/maps and client/wrap/maps
			if ((group == GROUP_SERVER || group == GROUP_CLIENT) && IsMapEntFile(NormalizeName(relPath)))
			{
				while (!data.empty() && data.back() == '\0')
					data.pop_back();
			}

			m_map.AddFile(prefix + relPath, std::move(data));
		}

		// minimap overview: resource/overviews/<map pak>.txt holds pos_x / pos_y / scale
		const std::string ovPath = "overview/wrap/resource/overviews/" + m_mapPakStem + ".txt";
		if (const auto it = m_map.fileIndex.find(NormalizeName(ovPath)); it != m_map.fileIndex.end())
		{
			m_overviewFile = true;

			std::istringstream ss(m_map.fileData[it->second]);
			for (std::string line; std::getline(ss, line);)
			{
				std::istringstream ls(line);
				std::vector<std::string> parts;
				for (std::string p; ls >> p;)
					parts.emplace_back(p);

				if (parts.size() != 2)
					continue;

				static const char* const keys[3] = { "pos_x", "pos_y", "scale" };
				for (int k = 0; k < 3; k++)
				{
					if (parts[0] == keys[k])
					{
						m_overview[k] = parts[1];
						m_hasOverview[k] = true;
					}
				}
			}
		}
		else
			Log("rsxlib: %s.rpak has no resource/overviews/%s.txt\n", m_mapPakStem.c_str(), m_mapPakStem.c_str());
	}

	rsx_status CMapBuilder::FindBsp()
	{
		// client lumps: client/wrap/maps/<bsp>.bsp.<LLLL>.client.bsp_lump
		static const std::string dir = "client/wrap/maps/";
		static const std::string suffix = ".client.bsp_lump";

		std::set<std::string> stems;
		for (const std::string& path : m_map.filePaths)
		{
			if (!path.starts_with(dir) || path.find('/', dir.size()) != std::string::npos || !path.ends_with(".bsp.0012" + suffix))
				continue;

			const std::string file = path.substr(dir.size());
			stems.insert(file.substr(0, file.find(".bsp.")));
		}

		if (m_opts.bsp && *m_opts.bsp)
			m_map.bspName = m_opts.bsp;
		else
		{
			if (stems.size() != 1)
			{
				std::string list;
				for (const std::string& s : stems)
					list += (list.empty() ? "" : ", ") + s;
				return Fail(RSX_E_NOT_FOUND, "cannot tell the bsp name from the client lumps: [%s] (set bsp)", list.c_str());
			}

			m_map.bspName = *stems.begin();
		}

		const std::string prefix = NormalizeName(dir + m_map.bspName + ".bsp.");
		for (size_t i = 0; i < m_map.filePaths.size(); i++)
		{
			const std::string lower = NormalizeName(m_map.filePaths[i]);
			if (!lower.starts_with(prefix) || !lower.ends_with(suffix) || lower.size() != prefix.size() + 4 + suffix.size())
				continue;

			char* end = nullptr;
			const std::string hex = lower.substr(prefix.size(), 4);
			const unsigned long id = strtoul(hex.c_str(), &end, 16);
			if (end && *end == '\0' && id < 256)
				m_map.lumpFile[id] = static_cast<int32_t>(i);
		}

		std::string lost;
		for (const uint32_t id : s_neededLumps)
		{
			if (!m_map.Lump(id))
				lost += std::format("{}{:04X}", lost.empty() ? "" : " ", id);
		}

		if (!lost.empty())
			return Fail(RSX_E_NOT_FOUND, "lumps missing for bsp %s: %s", m_map.bspName.c_str(), lost.c_str());

		return RSX_OK;
	}

	// export_map_collision.py check_lumps (seen on mp_rr_arena_habitat: lumps left compressed)
	rsx_status CMapBuilder::CheckLumps()
	{
		const std::string& md = *m_map.Lump(LUMP_MODELS);
		if (md.size() < 64)
			return Fail(RSX_E_BAD_DATA, "%s: 000E (models) is empty", m_map.bspName.c_str());

		float mins[3], maxs[3], scale;
		ReadAt(md, 0, mins);
		ReadAt(md, 12, maxs);
		ReadAt(md, 60, scale);

		bool sane = scale == ldexpf(1.f, -16) || scale == ldexpf(1.f, -15) || scale == ldexpf(1.f, -14) || scale == ldexpf(1.f, -13);
		for (int a = 0; a < 3; a++)
			sane = sane && fabsf(mins[a]) < 1e6f && fabsf(maxs[a]) < 1e6f && mins[a] < maxs[a];

		if (!sane)
			return Fail(RSX_E_BAD_DATA, "%s: 000E worldspawn looks wrong: mins (%g %g %g) maxs (%g %g %g) decodeScale %g",
				m_map.bspName.c_str(), mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2], scale);

		const std::string& gl = *m_map.Lump(LUMP_GAME_LUMP);
		uint32_t id = 0;
		if (gl.size() < 20 || !ReadAt(gl, 4, id) || id != SPRP_ID)
			return Fail(RSX_E_BAD_DATA, "%s: 0023 (game lump) has no sprp (%zu bytes)", m_map.bspName.c_str(), gl.size());

		return RSX_OK;
	}

	// place_prop_collision.py parse_sprp + bvh_prop_refs + load_map
	rsx_status CMapBuilder::ParseProps()
	{
		const std::string& gl = *m_map.Lump(LUMP_GAME_LUMP);

		int32_t lumpCount = 0;
		ReadAt(gl, 0, lumpCount);

		uint16_t version = 0;
		ReadAt(gl, 4 + 6, version); // first directory entry: u32 id, u16 flags, u16 version
		m_sprpVersion = version;

		const size_t base = 4 + static_cast<size_t>(std::max(lumpCount, 0)) * 16;
		int32_t dictCount = 0;
		if (!ReadAt(gl, base, dictCount) || dictCount < 0)
			return Fail(RSX_E_BAD_DATA, "sprp: bad model dictionary");

		for (int32_t i = 0; i < dictCount; i++)
		{
			const size_t o = base + 4 + static_cast<size_t>(i) * 128;
			if (o + 128 > gl.size())
				return Fail(RSX_E_BAD_DATA, "sprp: model dictionary out of range");

			m_map.sprpNames.emplace_back(gl.data() + o, strnlen(gl.data() + o, 128));
		}

		size_t off = base + 4 + static_cast<size_t>(dictCount) * 128;
		int32_t propCount = 0;
		if (!ReadAt(gl, off, propCount) || propCount < 0)
			return Fail(RSX_E_BAD_DATA, "sprp: bad prop count");
		off += 12; // propCount + two counts the tools do not use

		m_props.resize(static_cast<size_t>(propCount));
		for (int32_t i = 0; i < propCount; i++)
		{
			const size_t o = off + static_cast<size_t>(i) * 64;
			SprpProp_t& p = m_props[static_cast<size_t>(i)];

			if (!ReadAt(gl, o, p.origin) || !ReadAt(gl, o + 12, p.angles) || !ReadAt(gl, o + 24, p.scale)
				|| !ReadAt(gl, o + 28, p.modelIndex) || !ReadAt(gl, o + 30, p.solid) || !ReadAt(gl, o + 31, p.flags))
				return Fail(RSX_E_BAD_DATA, "sprp: prop %d out of range", i);

			if (p.modelIndex >= m_map.sprpNames.size())
				return Fail(RSX_E_BAD_DATA, "sprp: prop %d uses model %u of %zu", i, p.modelIndex, m_map.sprpNames.size());

			if (p.scale == 0.f)
				p.scale = 1.f;
		}

		// worldspawn dmodel_t: mins, maxs, firstMesh, meshCount, bvhNode, bvhLeaf, vertIndex, flags, origin, decodeScale
		const std::string& md = *m_map.Lump(LUMP_MODELS);
		uint32_t bvhNode = 0, bvhLeaf = 0;
		float decodeScale = 0.f;
		ReadAt(md, 32, bvhNode);
		ReadAt(md, 36, bvhLeaf);
		ReadAt(md, 48, m_origin);
		ReadAt(md, 60, decodeScale);
		m_qscale = static_cast<double>(decodeScale) * 65536.0;

		if (bvhNode != 0 || bvhLeaf != 0)
			return Fail(RSX_E_BAD_DATA, "worldspawn bvhNode/bvhLeaf are (%u, %u), expected (0, 0)", bvhNode, bvhLeaf);

		auto addRef = [this](const uint32_t dword, const uint32_t contents, const int16_t (*bounds)[2]) -> rsx_status
			{
				const uint32_t pi = dword & PROP_INDEX_MASK;
				if (pi >= m_props.size())
					return Fail(RSX_E_BAD_DATA, "bvh prop index %u >= sprp count %zu", pi, m_props.size());

				auto [it, inserted] = m_refs.try_emplace(pi, PropRef_t{ dword, contents, false, {} });
				if (bounds)
				{
					it->second.hasBounds = true;
					memcpy(it->second.bounds, bounds, sizeof(it->second.bounds));
				}
				return RSX_OK;
			};

		return WalkPropRefs(*m_map.Lump(LUMP_BVH_NODES), addRef);
	}

	// walk the worldspawn tree from its root (the lump also holds the other brush models' trees): onRef for every
	// static prop child (bounds: its node box) and every static prop in a bundle (bounds NULL)
	rsx_status CMapBuilder::WalkPropRefs(const std::string& nodes, const RefFn& onRef) const
	{
		const std::string& masksRaw = *m_map.Lump(LUMP_CONTENTS_MASKS);
		const std::string& leafs = *m_map.Lump(LUMP_BVH_LEAF_DATA);

		auto mask = [&masksRaw](const uint32_t i) -> uint32_t { uint32_t v = 0; ReadAt(masksRaw, static_cast<size_t>(i) * 4, v); return v; };
		auto leaf = [&leafs](const size_t i, uint32_t& v) -> bool { return ReadAt(leafs, i * 4, v); };

		std::vector<uint32_t> stack{ 0u };
		std::unordered_set<uint32_t> seen;

		while (!stack.empty())
		{
			const uint32_t k = stack.back();
			stack.pop_back();

			if (!seen.insert(k).second)
				continue;

			int16_t ax[24];
			uint32_t w[4];
			if (!ReadAt(nodes, static_cast<size_t>(k) * 64, ax) || !ReadAt(nodes, static_cast<size_t>(k) * 64 + 48, w))
				return Fail(RSX_E_BAD_DATA, "bvh node %u out of range", k);

			const uint32_t cm = mask(w[0] & 0xFF);
			const uint32_t idx[4] = { w[0] >> 8, w[1] >> 8, w[2] >> 8, w[3] >> 8 };
			const int ty[4] = { static_cast<int>(w[2] & 0xF), static_cast<int>((w[2] >> 4) & 0xF), static_cast<int>(w[3] & 0xF), static_cast<int>((w[3] >> 4) & 0xF) };

			for (int c = 0; c < 4; c++)
			{
				if (ty[c] == CHILD_NODE)
					stack.push_back(idx[c]);
				else if (ty[c] == CHILD_STATIC_PROP)
				{
					int16_t bounds[3][2];
					for (int a = 0; a < 3; a++)
					{
						bounds[a][0] = ax[a * 8 + c];
						bounds[a][1] = ax[a * 8 + 4 + c];
					}

					uint32_t dw = 0;
					if (!leaf(idx[c], dw))
						return Fail(RSX_E_BAD_DATA, "bvh leaf %u out of range", idx[c]);

					if (const rsx_status st = onRef(dw, cm, bounds); st != RSX_OK)
						return st;
				}
				else if (ty[c] == CHILD_BUNDLE)
				{
					const size_t ix = idx[c];
					uint32_t cnt = 0;
					if (!leaf(ix, cnt))
						return Fail(RSX_E_BAD_DATA, "bvh bundle %zu out of range", ix);

					size_t o = 1 + static_cast<size_t>(cnt);
					for (uint32_t s = 0; s < cnt; s++)
					{
						uint32_t entry = 0;
						if (!leaf(ix + 1 + s, entry))
							return Fail(RSX_E_BAD_DATA, "bvh bundle %zu out of range", ix);

						if (((entry >> 8) & 0xFF) == CHILD_STATIC_PROP)
						{
							uint32_t dw = 0;
							if (!leaf(ix + o, dw))
								return Fail(RSX_E_BAD_DATA, "bvh bundle %zu out of range", ix);

							if (const rsx_status st = onRef(dw, mask(entry & 0xFF), nullptr); st != RSX_OK)
								return st;
						}

						o += entry >> 16;
					}
				}
			}
		}

		return RSX_OK;
	}

	// crop_map_collision.py aabb_hits_sphere (python float math)
	static bool AabbHitsSphere(const double lo[3], const double hi[3], const std::array<double, 4>& s)
	{
		double d2 = 0.0;
		for (int j = 0; j < 3; j++)
		{
			if (s[j] < lo[j])
				d2 += (lo[j] - s[j]) * (lo[j] - s[j]);
			else if (s[j] > hi[j])
				d2 += (s[j] - hi[j]) * (s[j] - hi[j]);
		}
		return d2 <= s[3] * s[3];
	}

	// crop_map_collision.py walk(prune=True): every worldspawn node child (other than NO_CHILD / SKIP) whose stored
	// box, grown by one bounds step, misses all spheres becomes NO_CHILD; then the prop references of the cropped tree
	rsx_status CMapBuilder::CropBvh()
	{
		const int32_t fileIdx = m_map.lumpFile[LUMP_BVH_NODES];
		std::string& nodes = m_map.fileData[static_cast<size_t>(fileIdx)];
		if (!(m_opts.flags & RSX_MAP_NO_TERRAIN))
			m_uncroppedNodes = nodes;
		constexpr int NO_CHILD = 1, SKIP = 2;
		const double eps = m_qscale;

		std::vector<uint32_t> stack{ 0u };
		std::unordered_set<uint32_t> seen;
		while (!stack.empty())
		{
			const uint32_t k = stack.back();
			stack.pop_back();
			if (!seen.insert(k).second || static_cast<size_t>(k) * 64 + 64 > nodes.size())
				continue;

			const size_t off = static_cast<size_t>(k) * 64;
			int16_t ax[24];
			uint32_t w[4];
			ReadAt(nodes, off, ax);
			ReadAt(nodes, off + 48, w);

			for (int c = 0; c < 4; c++)
			{
				const int t = static_cast<int>((w[2 + c / 2] >> ((c % 2) * 4)) & 0xF);
				if (t == NO_CHILD || t == SKIP)
					continue;

				double lo[3], hi[3];
				for (int a = 0; a < 3; a++)
				{
					lo[a] = (m_origin[a] + ax[a * 8 + c] * m_qscale) - eps;
					hi[a] = (m_origin[a] + ax[a * 8 + 4 + c] * m_qscale) + eps;
				}

				if (!std::any_of(m_crop.begin(), m_crop.end(), [&](const std::array<double, 4>& s) { return AabbHitsSphere(lo, hi, s); }))
				{
					// the payload stays in the lumps, it is just no longer reachable from the root
					uint32_t& word = w[2 + c / 2];
					const int shift = (c % 2) * 4;
					word = (word & ~(0xFu << shift)) | (static_cast<uint32_t>(NO_CHILD) << shift);
					memcpy(nodes.data() + off + 48 + (2 + c / 2) * 4, &word, 4);
					m_cropPruned++;
					continue;
				}

				if (t == CHILD_NODE)
					stack.push_back(w[c] >> 8);
			}
		}

		// crop_map_collision.py: refs of the cropped lump (place_prop_collision.py load_map on the rewritten 0012)
		const rsx_status status = WalkPropRefs(nodes, [this](const uint32_t dword, uint32_t, const int16_t (*)[2]) -> rsx_status
			{
				m_cropRefs.insert(dword & PROP_INDEX_MASK);
				return RSX_OK;
			});
		if (status != RSX_OK)
			return status;

		Log("rsxlib: crop to %zu sphere%s: %u BVH node child slots pruned, %zu of %zu BVH prop refs left\n", m_crop.size(),
			m_crop.size() == 1 ? "" : "s", m_cropPruned, m_cropRefs.size(), m_refs.size());
		return RSX_OK;
	}

	// crop_map_collision.py instance_hits_sphere: the placed box of the model's STLs, the origin when it has none
	bool CMapBuilder::HitsCrop(const SprpProp_t& p) const
	{
		const auto it = m_modelFiles.find(NormalizeName(m_map.sprpNames[p.modelIndex]));
		if (it == m_modelFiles.end() || !it->second.hasBox)
		{
			return std::any_of(m_crop.begin(), m_crop.end(), [&](const std::array<double, 4>& s)
				{
					const double dx = p.origin[0] - s[0], dy = p.origin[1] - s[1], dz = p.origin[2] - s[2];
					return dx * dx + dy * dy + dz * dz <= s[3] * s[3];
				});
		}

		const ModelFiles_t& m = it->second;
		constexpr double degToRad = 3.141592653589793 / 180.0;
		const double pr = p.angles[0] * degToRad, yr = p.angles[1] * degToRad, rr = p.angles[2] * degToRad;
		const double sp = sin(pr), cp = cos(pr), sy = sin(yr), cy = cos(yr), sr = sin(rr), cr = cos(rr);
		const double M[3][3] = {
			{ cp * cy, sr * sp * cy - cr * sy, cr * sp * cy + sr * sy },
			{ cp * sy, sr * sp * sy + cr * cy, cr * sp * sy - sr * cy },
			{ -sp, sr * cp, cr * cp },
		};
		const double s = p.scale; // 0 was made 1 in ParseProps (the script: float(scale) or 1.0)

		double lo[3] = { 1e30, 1e30, 1e30 }, hi[3] = { -1e30, -1e30, -1e30 };
		for (const double x : { m.lo[0], m.hi[0] })
			for (const double y : { m.lo[1], m.hi[1] })
				for (const double z : { m.lo[2], m.hi[2] })
					for (int j = 0; j < 3; j++)
					{
						const double v = p.origin[j] + s * (M[j][0] * x + M[j][1] * y + M[j][2] * z);
						lo[j] = std::min(lo[j], v);
						hi[j] = std::max(hi[j], v);
					}

		return std::any_of(m_crop.begin(), m_crop.end(), [&](const std::array<double, 4>& sp4) { return AabbHitsSphere(lo, hi, sp4); });
	}

	// crop_map_collision.py: kept = placed mesh touches a sphere, or the cropped BVH references it
	void CMapBuilder::ComputeKeep()
	{
		m_keep.assign(m_props.size(), false);
		for (size_t pi = 0; pi < m_props.size(); pi++)
			m_keep[pi] = m_cropRefs.contains(static_cast<uint32_t>(pi)) || HitsCrop(m_props[pi]);
	}

	// model collision as rsx.exe exports it (mdl_=stl_respawn_physics, -exportfullpaths), keyed by sprp name
	void CMapBuilder::CollectModels(const bool sharedPhase, const std::vector<std::string>& wanted)
	{
		// mdl_ assets of the map pak (phase A) or of any shared pak (phase B, last match wins like the export)
		std::unordered_map<uint64_t, CAsset*> byGuid;
		for (const auto& lookup : g_assetData.v_assets)
		{
			if (lookup.m_asset->GetAssetType() != TYPE_MODEL)
				continue;
			if (!sharedPhase && GroupOf(lookup.m_asset) != GROUP_MAP)
				continue;
			byGuid[lookup.m_guid] = lookup.m_asset;
		}

		std::unordered_set<std::string> referenced;
		for (const auto& [pi, ref] : m_refs)
			referenced.insert(NormalizeName(m_map.sprpNames[m_props[pi].modelIndex]));

		for (const std::string& sprpName : wanted)
		{
			const auto it = byGuid.find(RTech::StringToGuid(sprpName.c_str()));
			if (it == byGuid.end())
				continue;

			CAsset* const asset = it->second;
			const std::string key = NormalizeName(sprpName);

			ModelCollision_t coll;
			if (!GetModelCollision(asset, coll))
				continue;

			// the tools find the STL as <sprp name without extension>.stl, rsx writes it as <asset name without extension>.stl
			const std::filesystem::path sprpPath(ForwardSlashes(sprpName));
			const std::filesystem::path assetPath(ForwardSlashes(asset->GetAssetName()));
			if (NormalizeName((sprpPath.parent_path() / sprpPath.stem()).string()) != NormalizeName((assetPath.parent_path() / assetPath.stem()).string()))
			{
				Log("rsxlib: model %s is stored as %s, skipped\n", sprpName.c_str(), asset->GetAssetName().c_str());
				continue;
			}

			ModelFiles_t& files = m_modelFiles[key];
			files.found = true;
			files.fromShared = sharedPhase;
			files.assetName = ForwardSlashes(asset->GetAssetName());
			files.hasD0 = !coll.detail[0].empty();
			files.hasD1 = !coll.merged && !coll.detail[1].empty();

			// crop_map_collision.py model_bbox: every vertex of <name>.stl and <name>_d1.stl
			files.hasBox = false;
			for (int d = 0; d < 2; d++)
			{
				if (!(d == 0 ? files.hasD0 : files.hasD1))
					continue;
				for (const rsx_tri& t : coll.detail[d])
					for (const float* v : { t.a, t.b, t.c })
						for (int j = 0; j < 3; j++)
						{
							if (!files.hasBox)
							{
								files.lo[0] = files.lo[1] = files.lo[2] = 1e30;
								files.hi[0] = files.hi[1] = files.hi[2] = -1e30;
								files.hasBox = true;
							}
							files.lo[j] = std::min(files.lo[j], static_cast<double>(v[j]));
							files.hi[j] = std::max(files.hi[j], static_cast<double>(v[j]));
						}
			}

			if (referenced.contains(key))
			{
				files.tris[0] = std::move(coll.detail[0]);
				if (files.hasD1)
					files.tris[1] = std::move(coll.detail[1]);
			}
		}
	}

	rsx_status CMapBuilder::LoadShared()
	{
		// place_prop_collision.py missing_models: BVH-referenced models with no STL at all (cropped: of the kept
		// instances only, so models used only outside the spheres do not pull in common.rpak)
		std::map<std::string, std::string> missing; // lower -> name
		for (const auto& [pi, ref] : m_refs)
		{
			if (!Kept(pi))
				continue;
			const std::string& name = m_map.sprpNames[m_props[pi].modelIndex];
			const auto it = m_modelFiles.find(NormalizeName(name));
			if (it == m_modelFiles.end() || (!it->second.hasD0 && !it->second.hasD1))
				missing.try_emplace(NormalizeName(name), name);
		}

		if (missing.empty())
			return RSX_OK;

		if (m_sharedStems.empty())
		{
			Log("rsxlib: %zu BVH-referenced models are not in %s.rpak and no shared paks are set\n", missing.size(), m_mapPakStem.c_str());
			return RSX_OK;
		}

		Log("rsxlib: %zu BVH-referenced models not in %s.rpak, trying the shared paks\n", missing.size(), m_mapPakStem.c_str());

		// One shared pak at a time, stopping once nothing is missing: the script loads all of them together,
		// which peaks at several GB with common.rpak although the models are often all in common_mp.
		for (const std::string& stem : m_sharedStems)
		{
			if (missing.empty())
				break;

			if (const rsx_status status = LoadPaks({ (m_paksDir / (stem + ".rpak")).string() }, "mdl_,asqd,Ptch"); status != RSX_OK)
				return status;

			ClassifyContainers();

			std::vector<std::string> wanted;
			for (const auto& [lower, name] : missing)
				wanted.emplace_back(name);

			CollectModels(true, wanted);

			for (auto it = missing.begin(); it != missing.end();)
			{
				const auto files = m_modelFiles.find(it->first);
				if (files != m_modelFiles.end() && (files->second.hasD0 || files->second.hasD1))
				{
					Log("rsxlib: %s from %s.rpak\n", it->second.c_str(), stem.c_str());
					it = missing.erase(it);
				}
				else
					it++;
			}
		}

		for (const auto& [lower, name] : missing)
			Log("rsxlib: still missing %s\n", name.c_str());

		if (!missing.empty())
			Log("rsxlib: %zu BVH-referenced models have no collision mesh\n", missing.size());

		return RSX_OK;
	}

	// place_prop_collision.py main(): instance rows, delivered models, csv
	void CMapBuilder::BuildRows()
	{
		// delivered models: both detail levels of every BVH-referenced model, sorted like the tool's ship list
		// (cropped: crop_map_collision.py's props/, the models of the kept BVH-referenced instances)
		std::map<std::string, std::string> ship; // lower asset name -> sprp key
		for (const auto& [pi, ref] : m_refs)
		{
			if (!Kept(pi))
				continue;
			const std::string key = NormalizeName(m_map.sprpNames[m_props[pi].modelIndex]);
			const auto it = m_modelFiles.find(key);
			if (it != m_modelFiles.end() && (it->second.hasD0 || it->second.hasD1))
				ship.try_emplace(NormalizeName(it->second.assetName), key);
		}

		for (const auto& [lowerAsset, key] : ship)
		{
			ModelFiles_t& files = m_modelFiles.at(key);
			const uint32_t index = static_cast<uint32_t>(m_map.modelNames.size());

			m_map.modelNames.emplace_back(files.assetName);
			m_map.modelTris[0].emplace_back(std::move(files.tris[0]));
			m_map.modelTris[1].emplace_back(std::move(files.tris[1]));
			m_map.modelIndex.emplace(key, index);
			m_map.modelIndex.try_emplace(lowerAsset, index);

			rsx_map_model model{};
			model.from_shared = files.fromShared ? 1u : 0u;
			m_map.models.emplace_back(model);
		}

		m_map.props.resize(m_props.size());
		m_map.boundsErr.assign(m_props.size(), std::numeric_limits<double>::quiet_NaN());
		uint32_t placed = 0;
		size_t totalTris = 0;

		for (size_t pi = 0; pi < m_props.size(); pi++)
		{
			const SprpProp_t& p = m_props[pi];
			const std::string& name = m_map.sprpNames[p.modelIndex];
			const std::string key = NormalizeName(name);

			const auto filesIt = m_modelFiles.find(key);
			const ModelFiles_t* const files = filesIt != m_modelFiles.end() ? &filesIt->second : nullptr;
			const bool f0 = files && files->hasD0;
			const bool f1 = files && files->hasD1;

			const auto refIt = m_refs.find(static_cast<uint32_t>(pi));
			const PropRef_t* const ref = refIt != m_refs.end() ? &refIt->second : nullptr;

			const auto modelIt = m_map.modelIndex.find(key);
			const int32_t modelIndex = modelIt != m_map.modelIndex.end() ? static_cast<int32_t>(modelIt->second) : -1;

			// movement collision: bit 31 -> detail 1 (detail 0's part when there is no own detail 1), else detail 0
			const bool detail1 = ref && (ref->dword & LEAF_DETAIL1);
			const int rel = detail1 ? (f1 ? 1 : (f0 ? 0 : -1)) : (f0 ? 0 : -1);

			rsx_prop& row = m_map.props[pi];
			row.index = static_cast<uint32_t>(pi);
			row.model_index = modelIndex;
			memcpy(row.origin, p.origin, sizeof(row.origin));
			memcpy(row.angles, p.angles, sizeof(row.angles));
			row.scale = p.scale;
			row.solid = p.solid;
			row.flags = p.flags;
			row.in_bvh = ref ? 1 : 0;
			row.has_collision = rel >= 0 ? 1 : 0;
			row.contents = ref ? ref->contents : 0;
			row.leaf_dword = ref ? ref->dword : 0;
			row.bounds_err = -1.f;

			if (ref && modelIndex >= 0)
			{
				const std::vector<rsx_tri>* const tris[2] = { &m_map.modelTris[0][static_cast<size_t>(modelIndex)], &m_map.modelTris[1][static_cast<size_t>(modelIndex)] };

				// node bounds span detail 1 for bit-31 props, detail 0 + detail 1 for the others
				std::vector<const std::vector<rsx_tri>*> span;
				if (detail1)
				{
					if (rel >= 0)
						span.push_back(tris[rel]);
				}
				else
				{
					if (f0)
						span.push_back(tris[0]);
					if (f1)
						span.push_back(tris[1]);
				}

				if (ref->hasBounds && !span.empty())
				{
					// Source AngleMatrix, python float math
					constexpr double degToRad = 3.141592653589793 / 180.0;
					const double pr = p.angles[0] * degToRad, yr = p.angles[1] * degToRad, rr = p.angles[2] * degToRad;
					const double sp = sin(pr), cp = cos(pr), sy = sin(yr), cy = cos(yr), sr = sin(rr), cr = cos(rr);
					const double M[3][3] = {
						{ cp * cy, sr * sp * cy - cr * sy, cr * sp * cy + sr * sy },
						{ cp * sy, sr * sp * sy + cr * cy, cr * sp * sy - sr * cy },
						{ -sp, sr * cp, cr * cp },
					};
					const double o[3] = { p.origin[0], p.origin[1], p.origin[2] };
					const double s = p.scale;

					double lo[3] = { 1e30, 1e30, 1e30 };
					double hi[3] = { -1e30, -1e30, -1e30 };

					for (const std::vector<rsx_tri>* const list : span)
					{
						for (const rsx_tri& t : *list)
						{
							for (const float* v : { t.a, t.b, t.c })
							{
								for (int j = 0; j < 3; j++)
								{
									const double w = o[j] + s * (M[j][0] * v[0] + M[j][1] * v[1] + M[j][2] * v[2]);
									lo[j] = std::min(lo[j], w);
									hi[j] = std::max(hi[j], w);
								}
							}
						}
					}

					double e = 0.0;
					for (int j = 0; j < 3; j++)
					{
						const double a = fabs(m_origin[j] + ref->bounds[j][0] * m_qscale - lo[j]);
						const double b = fabs(m_origin[j] + ref->bounds[j][1] * m_qscale - hi[j]);
						e = j == 0 ? std::max(a, b) : std::max(e, std::max(a, b));
					}

					const double rounded = PyRound2(e);
					row.bounds_err = static_cast<float>(rounded);
					m_map.boundsErr[pi] = rounded;
				}

				if (rel >= 0)
				{
					row.tris = static_cast<uint32_t>(tris[rel]->size());
					if (Kept(pi))
					{
						totalTris += row.tris;
						placed++;
					}
				}
			}
		}

		// cropped: the csv rows crop_map_collision.py keeps (values as in the whole map's csv)
		if (!m_crop.empty())
		{
			std::vector<rsx_prop> props;
			std::vector<double> errs;
			for (size_t pi = 0; pi < m_props.size(); pi++)
			{
				if (!m_keep[pi])
					continue;
				props.push_back(m_map.props[pi]);
				errs.push_back(m_map.boundsErr[pi]);
			}
			m_map.props = std::move(props);
			m_map.boundsErr = std::move(errs);
		}

		m_map.info.prop_count = static_cast<uint32_t>(m_map.props.size());
		m_map.info.bvh_prop_count = static_cast<uint32_t>(std::count_if(m_map.props.begin(), m_map.props.end(), [](const rsx_prop& r) { return r.in_bvh != 0; }));

		Log("rsxlib: sprp v%u: %zu instances, %zu models, %zu BVH prop refs; movement collision: %u instances, %zu triangles, %zu models\n",
			m_sprpVersion, m_props.size(), m_map.sprpNames.size(), m_refs.size(), placed, totalTris, m_map.models.size());
		if (!m_crop.empty())
			Log("rsxlib: crop keeps %u of %zu instances (%u BVH-referenced)\n", m_map.info.prop_count, m_props.size(), m_map.info.bvh_prop_count);
	}

	void CMapBuilder::BuildTerrain()
	{
		auto view = [this](const uint32_t id) -> BSPLumpView_t
			{
				const std::string* const lump = m_map.Lump(id);
				return lump ? BSPLumpView_t{ lump->data(), lump->size() } : BSPLumpView_t{};
			};

		WorldCollisionLumps_t lumps;
		lumps.models = view(LUMP_MODELS);
		lumps.masks = view(LUMP_CONTENTS_MASKS);
		lumps.nodes = m_uncroppedNodes.empty() ? view(LUMP_BVH_NODES) : BSPLumpView_t{ m_uncroppedNodes.data(), m_uncroppedNodes.size() };
		lumps.leafs = view(LUMP_BVH_LEAF_DATA);
		lumps.heightfields = view(LUMP_HEIGHTFIELDS);
		lumps.heights = view(LUMP_HEIGHTFIELD_HEIGHTS);

		m_map.info.heightfield_count = static_cast<uint32_t>(lumps.heightfields.size / 40);
		if (m_opts.flags & RSX_MAP_NO_TERRAIN)
			return; // the caller decodes lumps 0015 / 0016 itself (navdemo)

		std::vector<Triangle> tris;
		size_t holes = 0;
		if (!Coll_DecodeWorldHeightfields(lumps, tris, &holes))
			Log("rsxlib: %s: worldspawn tree unreadable, no terrain\n", m_map.bspName.c_str());

		m_map.terrain.resize(tris.size());
		for (size_t i = 0; i < tris.size(); i++)
		{
			const Triangle& t = tris[i];
			rsx_tri& r = m_map.terrain[i];
			r.a[0] = t.a.x; r.a[1] = t.a.y; r.a[2] = t.a.z;
			r.b[0] = t.b.x; r.b[1] = t.b.y; r.b[2] = t.b.z;
			r.c[0] = t.c.x; r.c[1] = t.c.y; r.c[2] = t.c.z;
			r.contents = t.flags;
		}

		m_map.info.terrain_tri_count = static_cast<uint32_t>(tris.size());
		m_map.info.terrain_hole_tri_count = static_cast<uint32_t>(holes);

		if (!tris.empty())
			Log("rsxlib: terrain: %u heightfields, %zu triangles (%zu hole triangles left out)\n", m_map.info.heightfield_count, tris.size(), holes);
	}

	// export_map_collision.py step 7
	void CMapBuilder::BuildMapInfo()
	{
		const std::string& md = *m_map.Lump(LUMP_MODELS);
		uint32_t vertIndex = 0, bvhFlags = 0;
		float decodeScale = 0.f;
		ReadAt(md, 40, vertIndex);
		ReadAt(md, 44, bvhFlags);
		ReadAt(md, 60, decodeScale);

		rsx_map_info& info = m_map.info;
		info.sprp_version = m_sprpVersion;
		memcpy(info.worldspawn_origin, m_origin, sizeof(info.worldspawn_origin));
		info.worldspawn_decode_scale = decodeScale;
		info.node_bounds_step = static_cast<float>(m_qscale);
		info.worldspawn_vert_index = vertIndex;
		info.worldspawn_bvh_flags = bvhFlags;
		info.has_overview = m_overviewFile && m_hasOverview[0] && m_hasOverview[1] && m_hasOverview[2] ? 1u : 0u;
		info.overview_pos_x = m_hasOverview[0] ? strtof(m_overview[0].c_str(), nullptr) : 0.f;
		info.overview_pos_y = m_hasOverview[1] ? strtof(m_overview[1].c_str(), nullptr) : 0.f;
		info.overview_scale = m_hasOverview[2] ? strtof(m_overview[2].c_str(), nullptr) : 0.f;
		info.model_count = static_cast<uint32_t>(m_map.models.size());

		std::string present;
		for (const uint32_t id : s_collisionLumps)
		{
			if (m_map.Lump(id))
				present += std::format("{}{:04X}", present.empty() ? "" : " ", id);
		}

		const std::string* const hf = m_map.Lump(LUMP_HEIGHTFIELDS);

		std::vector<std::string>& lines = m_map.mapInfoLines;
		lines.emplace_back("bsp " + m_map.bspName);
		lines.emplace_back(std::format("sprp_version {}", m_sprpVersion));
		lines.emplace_back(std::format("worldspawn_origin {} {} {}", PyRepr(m_origin[0]), PyRepr(m_origin[1]), PyRepr(m_origin[2])));
		lines.emplace_back("worldspawn_decode_scale " + PyRepr(m_qscale / 65536.0));
		lines.emplace_back("node_bounds_step " + PyFormatG(m_qscale));
		lines.emplace_back(std::format("worldspawn_vert_index {}", vertIndex));
		lines.emplace_back(std::format("worldspawn_bvh_flags {}", bvhFlags));
		lines.emplace_back(std::format("heightfields {}", hf ? hf->size() / 40 : 0));
		lines.emplace_back("collision_lumps " + present);

		static const char* const keys[3] = { "pos_x", "pos_y", "scale" };
		for (int k = 0; k < 3; k++)
		{
			if (m_hasOverview[k])
				lines.emplace_back(std::format("overview_{} {}", keys[k], m_overview[k]));
		}
	}

	// RSX_MAP_COLLISION_LUMPS_ONLY: drop the render / other client lumps (most of the client data on big maps)
	void CMapBuilder::KeepCollisionLumpsOnly()
	{
		static constexpr uint32_t s_keep[] = { 0x03, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x23 };

		// only client lumps are dropped, the client .ent files stay
		std::vector<bool> keepFile(m_map.filePaths.size());
		for (size_t i = 0; i < m_map.filePaths.size(); i++)
			keepFile[i] = !(m_map.filePaths[i].starts_with("client/") && m_map.filePaths[i].ends_with(".bsp_lump"));
		for (const uint32_t id : s_keep)
		{
			if (m_map.lumpFile[id] >= 0)
				keepFile[static_cast<size_t>(m_map.lumpFile[id])] = true;
		}

		std::vector<int32_t> newIndex(m_map.filePaths.size(), -1);
		std::vector<std::string> paths, data;
		for (size_t i = 0; i < m_map.filePaths.size(); i++)
		{
			if (!keepFile[i])
				continue;

			newIndex[i] = static_cast<int32_t>(paths.size());
			paths.emplace_back(std::move(m_map.filePaths[i]));
			data.emplace_back(std::move(m_map.fileData[i]));
		}

		m_map.filePaths = std::move(paths);
		m_map.fileData = std::move(data);

		m_map.fileIndex.clear();
		for (size_t i = 0; i < m_map.filePaths.size(); i++)
			m_map.fileIndex.emplace(NormalizeName(m_map.filePaths[i]), static_cast<uint32_t>(i));

		for (int32_t& index : m_map.lumpFile)
			index = index >= 0 ? newIndex[static_cast<size_t>(index)] : -1;
	}

	void CMapBuilder::FinishPointers()
	{
		m_map.files.resize(m_map.filePaths.size());
		for (size_t i = 0; i < m_map.filePaths.size(); i++)
			m_map.files[i] = { m_map.filePaths[i].c_str(), m_map.fileData[i].data(), m_map.fileData[i].size() };

		for (size_t i = 0; i < m_map.models.size(); i++)
		{
			rsx_map_model& model = m_map.models[i];
			model.name = m_map.modelNames[i].c_str();
			model.detail0 = m_map.modelTris[0][i].data();
			model.detail0_count = static_cast<uint32_t>(m_map.modelTris[0][i].size());
			model.detail1 = m_map.modelTris[1][i].data();
			model.detail1_count = static_cast<uint32_t>(m_map.modelTris[1][i].size());
		}

		for (rsx_prop& prop : m_map.props)
			prop.model = m_map.sprpNames[m_props[prop.index].modelIndex].c_str();

		m_map.info.map = m_map.mapName.c_str();
		m_map.info.bsp = m_map.bspName.c_str();
	}

	rsx_status CMapBuilder::Build()
	{
		rsx_status status = ResolvePaks();
		if (status != RSX_OK)
			return status;

		// phase A: client + server_temp + map pak
		if ((status = LoadPhaseA()) != RSX_OK)
			return status;

		CollectFiles();

		if ((status = FindBsp()) != RSX_OK || (status = CheckLumps()) != RSX_OK || (status = ParseProps()) != RSX_OK)
			return status;

		// crop: the props / refs above are the whole map's (csv values); the tree is cropped before any model lookup
		for (uint32_t i = 0; m_opts.crop_spheres && i < m_opts.crop_sphere_count; i++)
		{
			const float* const s = m_opts.crop_spheres + i * 4;
			if (s[3] > 0.f)
				m_crop.push_back({ s[0], s[1], s[2], s[3] });
		}
		if (!m_crop.empty() && (status = CropBvh()) != RSX_OK)
			return status;

		// every model the sprp names (has_stl of the csv also covers props outside the BVH)
		std::vector<std::string> allModels;
		{
			std::unordered_set<std::string> seen;
			for (const std::string& name : m_map.sprpNames)
			{
				if (seen.insert(NormalizeName(name)).second)
					allModels.emplace_back(name);
			}
		}
		CollectModels(false, allModels);
		if (!m_crop.empty())
			ComputeKeep();

		// phase B: BVH-referenced models that live in the shared paks
		if ((status = LoadShared()) != RSX_OK)
			return status;
		if (!m_crop.empty())
			ComputeKeep(); // the shared models' boxes decide instances that were tested by their origin

		BuildRows();
		BuildTerrain();
		m_uncroppedNodes = std::string(); // (not needed after the terrain)
		BuildMapInfo();

		if (!m_crop.empty())
		{
			// crop_map_collision.py's cull.txt without its triangle counts (rsxlib does not decode BVH leaves)
			const std::string& md = *m_map.Lump(LUMP_MODELS);
			float decodeScale = 0.f;
			ReadAt(md, 60, decodeScale);
			std::string cull = std::format("bsp {}\nworldspawn origin ({}, {}, {}) decodeScale {}\n", m_map.bspName,
				PyRepr(m_origin[0]), PyRepr(m_origin[1]), PyRepr(m_origin[2]), PyFormatG(decodeScale));
			for (const auto& s : m_crop)
				cull += std::format("sphere {:.3f} {:.3f} {:.3f} {:.3f}\n", s[0], s[1], s[2], s[3]);
			cull += std::format("nodes pruned {}\n", m_cropPruned);
			m_map.AddFile("cull.txt", std::move(cull));
		}

		if (m_opts.flags & RSX_MAP_COLLISION_LUMPS_ONLY)
			KeepCollisionLumpsOnly();

		FinishPointers();

		return RSX_OK;
	}
}

//
// API
//
RSXLIB_API rsx_status rsx_map_open(const rsx_map_open_opts* const opts, rsx_map** const out)
{
	RSXLIB_REQUIRE_INIT();

	if (!out)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_open: out is NULL");

	*out = nullptr;

	if (!opts || (opts->size != sizeof(rsx_map_open_opts) && opts->size != RSX_MAP_OPEN_OPTS_V1_SIZE))
		return Fail(RSX_E_INVALID_ARG, "rsx_map_open: opts is NULL or opts->size is not sizeof(rsx_map_open_opts)");

	// API 1 callers pass the struct without the crop fields: those stay 0
	rsx_map_open_opts o{};
	memcpy(&o, opts, opts->size);
	o.size = sizeof(o);

	if (!o.paks_dir || !*o.paks_dir || !o.map || !*o.map)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_open: paks_dir and map are required");

	if (o.crop_sphere_count && !o.crop_spheres)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_open: crop_sphere_count without crop_spheres");

	if (!std::filesystem::is_directory(o.paks_dir))
		return Fail(RSX_E_NOT_FOUND, "paks_dir is not a directory: %s", o.paks_dir);

	std::unique_ptr<rsx_map> map = std::make_unique<rsx_map>();

	const auto start = std::chrono::steady_clock::now();
	const rsx_status status = CMapBuilder(o, *map).Build();

	if (status != RSX_OK || !(opts->flags & RSX_MAP_KEEP_LOADED))
		UnloadPaks();

	if (status != RSX_OK)
		return status;

	Log("rsxlib: map %s (bsp %s) ready in %.1f s: %zu files, %u props, %u models, %u terrain triangles\n",
		map->mapName.c_str(), map->bspName.c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
		map->files.size(), map->info.prop_count, map->info.model_count, map->info.terrain_tri_count);

	*out = map.release();
	return RSX_OK;
}

RSXLIB_API void rsx_map_close(rsx_map* const map)
{
	delete map;
}

RSXLIB_API const rsx_map_info* rsx_map_get_info(const rsx_map* const map)
{
	return map ? &map->info : nullptr;
}

RSXLIB_API rsx_status rsx_map_get_lump(const rsx_map* const map, const uint32_t lump_id, const void** const data, uint64_t* const size)
{
	if (!map || !data || !size)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_get_lump: NULL argument");

	const std::string* const lump = map->Lump(lump_id);
	if (!lump)
	{
		*data = nullptr;
		*size = 0;
		return Fail(RSX_E_NOT_FOUND, "bsp %s has no lump %04X", map->bspName.c_str(), lump_id);
	}

	*data = lump->data();
	*size = lump->size();
	return RSX_OK;
}

RSXLIB_API rsx_status rsx_map_get_props(const rsx_map* const map, const rsx_prop** const props, uint32_t* const count)
{
	if (!map || !props || !count)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_get_props: NULL argument");

	*props = map->props.data();
	*count = static_cast<uint32_t>(map->props.size());
	return RSX_OK;
}

RSXLIB_API uint32_t rsx_map_model_count(const rsx_map* const map)
{
	return map ? static_cast<uint32_t>(map->models.size()) : 0u;
}

RSXLIB_API const rsx_map_model* rsx_map_get_model(const rsx_map* const map, const uint32_t index)
{
	return map && index < map->models.size() ? &map->models[index] : nullptr;
}

RSXLIB_API const rsx_map_model* rsx_map_find_model(const rsx_map* const map, const char* const name)
{
	if (!map || !name)
		return nullptr;

	const auto it = map->modelIndex.find(NormalizeName(name));
	return it != map->modelIndex.end() ? &map->models[it->second] : nullptr;
}

RSXLIB_API rsx_status rsx_map_get_terrain(const rsx_map* const map, const rsx_tri** const tris, uint32_t* const count)
{
	if (!map || !tris || !count)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_get_terrain: NULL argument");

	*tris = map->terrain.data();
	*count = static_cast<uint32_t>(map->terrain.size());
	return RSX_OK;
}

RSXLIB_API uint32_t rsx_map_file_count(const rsx_map* const map)
{
	return map ? static_cast<uint32_t>(map->files.size()) : 0u;
}

RSXLIB_API const rsx_file* rsx_map_get_file(const rsx_map* const map, const uint32_t index)
{
	return map && index < map->files.size() ? &map->files[index] : nullptr;
}

RSXLIB_API const rsx_file* rsx_map_find_file(const rsx_map* const map, const char* const path)
{
	if (!map || !path)
		return nullptr;

	const auto it = map->fileIndex.find(NormalizeName(path));
	return it != map->fileIndex.end() ? &map->files[it->second] : nullptr;
}

// props_world/<bsp>_props_instances.csv as place_prop_collision.py writes it (csv module: \r\n, python float repr)
static std::string BuildPropsCsv(const rsx_map& map)
{
	std::string csv = "index,model,in_bvh,has_stl,solid,flags,contents,leaf_dword,ox,oy,oz,pitch,yaw,roll,scale,tris,bounds_err\r\n";
	csv.reserve(map.props.size() * 160);

	for (size_t i = 0; i < map.props.size(); i++)
	{
		const rsx_prop& p = map.props[i];
		const double boundsErr = map.boundsErr[i];

		csv += std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\r\n",
			p.index, p.model, p.in_bvh, p.has_collision, p.solid, p.flags,
			p.in_bvh ? std::format("0x{:08X}", p.contents) : "", p.in_bvh ? std::format("0x{:08X}", p.leaf_dword) : "",
			PyRepr(p.origin[0]), PyRepr(p.origin[1]), PyRepr(p.origin[2]),
			PyRepr(p.angles[0]), PyRepr(p.angles[1]), PyRepr(p.angles[2]), PyRepr(p.scale),
			p.tris, std::isnan(boundsErr) ? "" : PyRepr(boundsErr));
	}

	return csv;
}

static bool WriteFileBytes(const std::filesystem::path& path, const void* const data, const size_t size)
{
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);

	std::ofstream out(path, std::ios::out | std::ios::binary);
	if (!out.is_open())
		return false;

	out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
	return !out.fail();
}

RSXLIB_API rsx_status rsx_map_dump(const rsx_map* const map, const char* const out_dir)
{
	if (!map || !out_dir || !*out_dir)
		return Fail(RSX_E_INVALID_ARG, "rsx_map_dump: NULL argument");

	const std::filesystem::path root(out_dir);

	auto write = [&root](const std::string& rel, const void* const data, const size_t size) -> rsx_status
		{
			const std::filesystem::path path = root / std::filesystem::path(rel).make_preferred();
			return WriteFileBytes(path, data, size) ? RSX_OK : Fail(RSX_E_IO, "could not write %s", path.string().c_str());
		};

	rsx_status status = RSX_OK;

	for (const rsx_file& file : map->files)
	{
		if ((status = write(file.path, file.data, file.size)) != RSX_OK)
			return status;
	}

	// props/: <model>.stl (detail 0), <model>_d1.stl (own detail 1 part), model space, as rsx.exe writes them
	for (const rsx_map_model& model : map->models)
	{
		const std::filesystem::path name(model.name);
		const std::string base = "props/" + ForwardSlashes((name.parent_path() / name.stem()).string());

		if (model.detail0_count)
		{
			const std::string stl = RsxTrisToSTL(model.detail0, model.detail0_count, false);
			if ((status = write(base + ".stl", stl.data(), stl.size())) != RSX_OK)
				return status;
		}

		if (model.detail1_count)
		{
			const std::string stl = RsxTrisToSTL(model.detail1, model.detail1_count, false);
			if ((status = write(base + "_d1.stl", stl.data(), stl.size())) != RSX_OK)
				return status;
		}
	}

	const std::string worldDir = "props_world/" + map->bspName;

	const std::string csv = BuildPropsCsv(*map);
	if ((status = write(worldDir + "_props_instances.csv", csv.data(), csv.size())) != RSX_OK)
		return status;

	if (!map->terrain.empty())
	{
		// tools/bvh_decode.py write_stl: zero normals
		const std::string stl = RsxTrisToSTL(map->terrain.data(), map->terrain.size(), true);
		if ((status = write(worldDir + "_terrain_collision.stl", stl.data(), stl.size())) != RSX_OK)
			return status;
	}

	std::string info;
	for (const std::string& line : map->mapInfoLines)
		info += line + "\n";

	return write("map_info.txt", info.data(), info.size());
}

#endif // RSX_LIB
