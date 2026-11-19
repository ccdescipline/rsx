#include <pch.h>
#include <game/rtech/assets/settings_layout.h>
#include <game/rtech/cpakfile.h>
#include <game/rtech/utils/utils.h>
#include <imgui.h>

extern RSXSettings_t g_rsxSettings;
static const char* const s_PathPrefixSTLT = s_AssetTypePaths.find(AssetType_t::STLT)->second;

uint32_t SettingsLayout_GetFieldAlignmentForType(const eSettingsFieldType type)
{
	switch (type)
	{
	case eSettingsFieldType::ST_BOOL:
		return sizeof(bool);
	case eSettingsFieldType::ST_INTEGER:
	case eSettingsFieldType::ST_DYN_ARRAY:
		return sizeof(int);
	case eSettingsFieldType::ST_FLOAT:
	case eSettingsFieldType::ST_FLOAT2:
	case eSettingsFieldType::ST_FLOAT3:
		return sizeof(float);
	case eSettingsFieldType::ST_STRING:
	case eSettingsFieldType::ST_ASSET:
	case eSettingsFieldType::ST_ASSET_NOPRECACHE:
		return sizeof(void*);

	default: assert(0); return 0;
	}
}

bool SettingsFieldFinder_FindFieldByAbsoluteOffset(const SettingsLayoutAsset* const layout, const uint32_t targetOffset, SettingsLayoutFindByOffsetResult_s& result)
{
	for (const SettingsField& field : layout->layoutFields)
	{
		// Element stride is the layout's dataSize as is (engine SettingsLayoutLookup::elemSize).
		const uint32_t elemStride = layout->totalLayoutSize;
		const uint32_t originalBaseCurrentDepth = result.currentBase;

		if (targetOffset >= originalBaseCurrentDepth + (layout->arrayValueCount * elemStride))
			return false; // Beyond this layout.

		if (targetOffset < (originalBaseCurrentDepth + field.valueOffset))
			return false; // Invalid offset (i.e. we have 2 ints at 4 and 8, but target was 5).

		// [amos]: handle everything in our current layout, including nested arrays.
		// I haven't seen mods mapped to nested arrays yet, and I also haven't seen
		// dynamic arrays nested into static arrays yet in original paks, but RePak
		// supports nesting static arrays and dynamic arrays into static arrays.
		for (int currArrayIdx = 0; currArrayIdx < layout->arrayValueCount; currArrayIdx++)
		{
			const uint32_t elementBase = originalBaseCurrentDepth + (currArrayIdx * elemStride);
			const uint32_t absoluteFieldOffset = elementBase + field.valueOffset;

			const bool isStaticArray = field.dataType == eSettingsFieldType::ST_ARRAY;

			// [amos]: the first member of an element in a static array will
			// share the same offset as its static array. Delay it off to
			// the next recursion so we return the name of the member of the
			// element in the array instead since this function does a lookup
			// by absolute offsets, and static arrays technically don't exist
			// in that context. This is also required for constructing the 
			// field access path correctly for given offset.
			if (!isStaticArray && targetOffset == absoluteFieldOffset)
			{
				result.field = &field;
				result.fieldAccessPath.insert(0, field.fieldName);
				result.lastArrayIdx = currArrayIdx;

				return true;
			}

			// [amos]: getting offsets to dynamic arrays items outside the
			// game's runtime is not supported! Only static arrays are.
			if (isStaticArray)
			{
				const SettingsLayoutAsset* const subLayout = &layout->subHeaders[field.valueSubLayoutIdx];
				// static array elements start right at the field offset (engine GetSettingsArrayInfo)
				result.currentBase = absoluteFieldOffset;

				if (SettingsFieldFinder_FindFieldByAbsoluteOffset(subLayout, targetOffset, result))
				{
					result.fieldAccessPath.insert(0, std::format("{:s}[{:d}].", field.fieldName, result.lastArrayIdx));
					result.lastArrayIdx = currArrayIdx;

					return true;
				}

				result.currentBase = originalBaseCurrentDepth;
			}
		}
	}

	// Not found.
	return false;
}

void SettingsLayoutAsset::ParseAndSortFields()
{
	for (uint32_t i = 0; i < this->fieldCount; ++i)
	{
		const SettingsFieldMap_t& map = fieldMap[i];
		const SettingsField_t& entry = fieldData[map.fieldBucketIndex];

		assert(!entry.IsEmpty());

		SettingsField parsedEntry = {
			.fieldName = this->GetStringFromOffset(entry.nameOffset),
			.helpText = this->GetStringFromOffset(map.helpTextIndex),
			.valueOffset = entry.valueOffset,
			.valueSubLayoutIdx = entry.valueSubLayoutIdx,
			.dataType = entry.dataType
		};
		this->layoutFields.push_back(parsedEntry);
	}

	std::sort(this->layoutFields.begin(), this->layoutFields.end());

	// Also sort all the sub layouts.
	for (SettingsLayoutAsset& subLayout : subHeaders)
		subLayout.ParseAndSortFields();
}


void LoadSettingsLayoutAsset(CAssetContainer* pak, CAsset* asset)
{
	UNUSED(pak);

	CPakAsset* pakAsset = static_cast<CPakAsset*>(asset);

	SettingsLayoutHeader_v0_t* hdr = reinterpret_cast<SettingsLayoutHeader_v0_t*>(pakAsset->header());
	
	SettingsLayoutAsset* settingsLayoutAsset = new SettingsLayoutAsset(hdr);

	pakAsset->SetAssetName(settingsLayoutAsset->name, true);
	pakAsset->setExtraData(settingsLayoutAsset);
}

void PostLoadSettingsLayoutAsset(CAssetContainer* pak, CAsset* asset)
{
	UNUSED(pak);

	CPakAsset* pakAsset = static_cast<CPakAsset*>(asset);

	SettingsLayoutAsset* const layoutAsset = pakAsset->extraData<SettingsLayoutAsset* const>();

	layoutAsset->ParseAndSortFields();
}

enum eSettingsLayoutColumnID
{
	SLC_NAME,
	SLC_TYPE,
	SLC_VALUE_OFFSET,
	SLC_SUB_LAYOUT_INDEX,
	SLC_HELP_TEXT,

	_SLC_COUNT
};

struct SettingsLayoutPreviewState_s
{
	void ResetIndices(CAsset* const asset, const SettingsLayoutAsset* layout)
	{
		lastAssetCached = asset;

		previewList.clear();
		previewList.emplace_back(layout);
	}

	const SettingsLayoutAsset* GetCurrent()
	{
		return previewList.back();
	}

	const void SetCurrent(const SettingsLayoutAsset* layout)
	{
		previewList.emplace_back(layout);
	}

	bool HasParent() const
	{
		return previewList.size() > 1;
	}

	const void SetToParent()
	{
		previewList.pop_back();
	}

	const CAsset* lastAssetCached;
	std::vector<const SettingsLayoutAsset*> previewList;
};

static SettingsLayoutPreviewState_s s_settingsLayoutPreviewState;

void* PreviewSettingsLayoutAsset(CAsset* const asset, const bool firstFrameForAsset)
{
	UNUSED(firstFrameForAsset);
	CPakAsset* pakAsset = static_cast<CPakAsset*>(asset);

	const SettingsLayoutAsset* const layoutAsset = pakAsset->extraData<const SettingsLayoutAsset* const>();

	if (asset != s_settingsLayoutPreviewState.lastAssetCached)
		s_settingsLayoutPreviewState.ResetIndices(asset, layoutAsset);

	ImGui::BeginDisabled(!s_settingsLayoutPreviewState.HasParent());

	if (ImGui::Button("Return to Parent##SettingsLayoutPreview"))
		s_settingsLayoutPreviewState.SetToParent();

	ImGui::EndDisabled();
	ImGui::SameLine();

	const SettingsLayoutAsset* const currentLayoutAsset = s_settingsLayoutPreviewState.GetCurrent();
	const size_t numSubHeaders = currentLayoutAsset->subHeaders.size();

	ImGui::BeginDisabled(numSubHeaders == 0);

	if (ImGui::BeginCombo("Sub-layout", nullptr))
	{
		for (size_t i = 0; i < numSubHeaders; i++)
		{
			const SettingsLayoutAsset* const subLayout = &currentLayoutAsset->subHeaders[i];

			if (ImGui::Selectable(std::format("{:d}##SettingsLayoutPreview", i).c_str(), subLayout == currentLayoutAsset))
			{
				s_settingsLayoutPreviewState.SetCurrent(subLayout);
				break;
			}
		}

		ImGui::EndCombo();
	}

	ImGui::EndDisabled();

	constexpr ImGuiTableFlags tableFlags =
		ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable
		| /*ImGuiTableFlags_Sortable |*/ ImGuiTableFlags_SortMulti
		| ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_NoBordersInBody
		| ImGuiTableFlags_ScrollY /*| ImGuiTableFlags_SizingFixedFit*/;

	const ImVec2 outerSize = ImVec2(0.f, 0.f);

	if (ImGui::BeginTable("Settings Layout Fields", eSettingsLayoutColumnID::_SLC_COUNT, tableFlags, outerSize))
	{
		ImGui::TableSetupColumn("Field Name", ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoHide, 0.0f, eSettingsLayoutColumnID::SLC_NAME);
		ImGui::TableSetupColumn("Data Type", ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_WidthFixed, 0.0f, eSettingsLayoutColumnID::SLC_TYPE);
		ImGui::TableSetupColumn("Value Offset", ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_WidthFixed, 0.0f, eSettingsLayoutColumnID::SLC_VALUE_OFFSET);
		ImGui::TableSetupColumn("Layout Index", ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_WidthFixed, 0.0f, eSettingsLayoutColumnID::SLC_SUB_LAYOUT_INDEX);
		ImGui::TableSetupColumn("Help Text", ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_WidthFixed, 0.0f, eSettingsLayoutColumnID::SLC_HELP_TEXT);

		ImGui::TableSetupScrollFreeze(1, 1);

		ImGui::TableHeadersRow();

		for (size_t i = 0; i < currentLayoutAsset->layoutFields.size(); ++i)
		{
			ImGui::PushID(static_cast<int>(i));

			ImGui::TableNextRow(ImGuiTableRowFlags_None, 0.f);

			const SettingsField& layoutField = currentLayoutAsset->layoutFields[i];

			if (ImGui::TableSetColumnIndex(eSettingsLayoutColumnID::SLC_NAME))
				ImGui::TextUnformatted(layoutField.fieldName);

			if (ImGui::TableSetColumnIndex(eSettingsLayoutColumnID::SLC_TYPE))
				ImGui::TextUnformatted(Settings_GetTypeNameString(layoutField.dataType));

			if (ImGui::TableSetColumnIndex(eSettingsLayoutColumnID::SLC_VALUE_OFFSET))
				ImGui::Text("%u", layoutField.valueOffset);

			if (ImGui::TableSetColumnIndex(eSettingsLayoutColumnID::SLC_SUB_LAYOUT_INDEX))
				ImGui::Text("%u", layoutField.valueSubLayoutIdx);

			if (ImGui::TableSetColumnIndex(eSettingsLayoutColumnID::SLC_HELP_TEXT))
				ImGui::TextUnformatted(layoutField.helpText);
			
			ImGui::PopID();

		}

		ImGui::EndTable();
	}

	return nullptr;
}

// CSV field: quotes are doubled so help texts containing '"' keep the row intact.
static std::string SettingsLayout_CsvEscape(const char* const str)
{
	std::string out;

	for (const char* c = str; *c; ++c)
	{
		if (*c == '"')
			out += '"';

		out += *c;
	}

	return out;
}

// "offset" is relative to the start of one element of this (sub)layout; elements of an array
// are "dataSize" bytes apart (see the .json next to the table).
// memFiles: when set (rsxlib), every file goes there as (path, contents) instead of to disk.
#define SETTINGS_LAYOUT_TABLE_HEADER "\"fieldName\",\"dataType\",\"layoutIndex\",\"offset\",\"helpText\"\n"
static bool ExportSettingsLayoutInternal(const SettingsLayoutAsset* const hdr, const char* const path,
	const size_t relativePathIndex, std::vector<std::string>* const pSubLayouts, std::vector<std::pair<std::string, std::string>>* const memFiles)
{
	std::vector<std::string> subLayouts;

	std::stringstream out;
	out << SETTINGS_LAYOUT_TABLE_HEADER;

	for (size_t i = 0; i < hdr->fieldCount; i++)
	{
		const SettingsField& field = hdr->layoutFields[i];
		const char* const end = i == (hdr->fieldCount - 1) ? "\"" : "\"\n";

		out << "\"" << SettingsLayout_CsvEscape(field.fieldName) << "\",\"" << s_settingsFieldTypeNames[(int)field.dataType] << "\",\"" << field.valueSubLayoutIdx <<  "\",\"" << std::format("0x{:X}", field.valueOffset) << "\",\"" << SettingsLayout_CsvEscape(field.helpText) << end;

		if (field.dataType == eSettingsFieldType::ST_ARRAY || field.dataType == eSettingsFieldType::ST_DYN_ARRAY)
		{
			std::string subPath = path;

			if (!memFiles && !CreateDirectories(subPath))
				return false;

			subPath += '/';
			subPath += field.fieldName;

			const SettingsLayoutAsset* const sub = &hdr->subHeaders[field.valueSubLayoutIdx];

			if (!ExportSettingsLayoutInternal(sub, subPath.c_str(), relativePathIndex, &subLayouts, memFiles))
				return false;
		}
	}

	std::string exportPath = path;
	const size_t extensionIndex = exportPath.length();

	exportPath.append(".csv");

	if (pSubLayouts)
	{
		const char* const relativePath = &exportPath.c_str()[relativePathIndex];
		pSubLayouts->push_back(relativePath);
	}

	std::string outBuf = out.str();

	if (memFiles)
		memFiles->emplace_back(exportPath, outBuf);
	else
	{
		StreamIO tableIO;
		if (!tableIO.open(exportPath.c_str(), eStreamIOMode::Write))
		{
			assertm(false, "Failed to open table file for write.");
			return false;
		}

		tableIO.write(outBuf.c_str(), outBuf.length());
	}

	exportPath.resize(exportPath.length() + 1);
	exportPath.replace(extensionIndex, std::string::npos, ".json");

	StreamIO mapIO;
	if (!memFiles && !mapIO.open(exportPath.c_str(), eStreamIOMode::Write))
	{
		assertm(false, "Failed to open table file for write.");
		return false;
	}

	out.clear();
	out.str(std::string());

	out << "{\n";

	if (hdr->arrayValueCount > 1)
		out << "\t\"elementCount\": " << hdr->arrayValueCount << ",\n";

	// size of one element in bytes (engine SettingsLayoutHeader::dataSize), i.e. the array stride
	out << "\t\"dataSize\": " << hdr->totalLayoutSize << ",\n";

	const size_t numSublayoutPaths = subLayouts.size();

	// key kept for compatibility; the engine calls this field settingsAssetType (0 = player settings)
	const char* const end = numSublayoutPaths == 0 ? "\n" : ",\n";
	out << "\t\"extraDataSizeIndex\": " << hdr->extraDataSizeIndex << end;

	if (numSublayoutPaths > 0)
	{
		out << "\t\"subLayouts\": [\n";

		for (size_t i = 0; i < numSublayoutPaths; i++)
		{
			const char* const commaChar = i == (numSublayoutPaths - 1) ? "\"\n" : "\",\n";
			out << "\t\t\"" << subLayouts[i] << commaChar;
		}
		out << "\t]\n";
	}

	out << "}\n";

	outBuf = out.str();

	if (memFiles)
		memFiles->emplace_back(exportPath.c_str(), outBuf); // c_str: exportPath was resized one past ".json"
	else
		mapIO.write(outBuf.c_str(), outBuf.length());

	return true;
}

// memFiles: collect (path, contents) instead of writing to disk (rsxlib)
static bool ExportSettingsLayoutTo(CAsset* const asset, const std::filesystem::path& exportDir, std::vector<std::pair<std::string, std::string>>* const memFiles)
{
	CPakAsset* pakAsset = static_cast<CPakAsset*>(asset);

	SettingsLayoutAsset* const hdr = pakAsset->extraData<SettingsLayoutAsset* const>();

	std::filesystem::path exportPath = exportDir;
	const std::filesystem::path stltPath(asset->GetAssetName());

	// +1 to skip the '/' at the end.
	const size_t relativePathIndex = exportPath.string().length()+1;

	if (g_rsxSettings.exportPathsFull)
		exportPath.append(stltPath.parent_path().string());
	else
		exportPath.append(s_PathPrefixSTLT);

	if (!memFiles && !CreateDirectories(exportPath))
	{
		assertm(false, "Failed to create asset type directory.");
		return false;
	}

	std::string rootPath = exportPath.string();
	rootPath += '/';
	rootPath += stltPath.stem().string();

	if (!ExportSettingsLayoutInternal(hdr, rootPath.c_str(), relativePathIndex, nullptr, memFiles))
		return false;

	return true;
}

bool ExportSettingsLayout(CAsset* const asset, const int setting)
{
	UNUSED(setting);

	return ExportSettingsLayoutTo(asset, g_rsxSettings.GetExportDirectory(), nullptr);
}

// rsxlib: the files ExportSettingsLayout writes, as (path relative to the export dir, contents)
bool SettingsLayout_RenderFiles(CAsset* const asset, std::vector<std::pair<std::string, std::string>>& files)
{
	// any root works: the relative paths, also the ones inside the .json files, do not depend on it
	const std::filesystem::path root("rsxlib");
	const size_t skip = root.string().length() + 1;

	std::vector<std::pair<std::string, std::string>> fullPathFiles;
	if (!ExportSettingsLayoutTo(asset, root, &fullPathFiles))
		return false;

	for (auto& [path, data] : fullPathFiles)
		files.emplace_back(path.substr(skip), std::move(data));

	return true;
}

void InitSettingsLayoutAssetType()
{
	AssetTypeBinding_t type =
	{
		.name = "Settings Layout",
		.type = 'tlts',
		.headerAlignment = 8,
		.loadFunc = LoadSettingsLayoutAsset,
		.postLoadFunc = PostLoadSettingsLayoutAsset,
		.previewFunc = PreviewSettingsLayoutAsset,
		.e = { ExportSettingsLayout, 0, nullptr, 0ull },
	};

	REGISTER_TYPE(type);
}