#pragma once
#include <set>

struct Triangle
{
	Vector a;
	Vector b;
	Vector c;

	uint32_t flags;
};

struct Quad
{
	Vector a;
	Vector b;
	Vector c;
	Vector d;

	uint32_t flags;
};

// Engine CollPackedPos_s: three signed 16-bit coordinates. The engine widens each to
// int32 as (q << 16) and multiplies by the BVH decodeScale (CollPoly_Visit_5/7):
//   pos = origin + float(q * 65536) * decodeScale
struct PackedVector // TODO: move elsewhere
{
	int16_t x, y, z;

	Vector Decode(const Vector& origin, const float decodeScale) const
	{
		return Vector(
			static_cast<float>(static_cast<int32_t>(x) * 65536) * decodeScale + origin.x,
			static_cast<float>(static_cast<int32_t>(y) * 65536) * decodeScale + origin.y,
			static_cast<float>(static_cast<int32_t>(z) * 65536) * decodeScale + origin.z
		);
	}
};

// intermediate data for exporting a model of some bsp data
struct CollisionModel_t
{
	std::vector<Triangle> tris;
	std::vector<Quad> quads;

	bool IsEmpty() const { return tris.empty() && quads.empty(); }

	// tris, then every quad as (a, b, c) + (b, d, c): the triangles exportSTL writes, in that order
	void GetTriangles(std::vector<Triangle>& out) const;

	bool exportSTL(const std::filesystem::path& out);
	bool exportOBJ(const std::filesystem::path& out);

	// binary STL of a triangle list; zeroNormals writes 0,0,0 normals (tools/bvh_decode.py write_stl)
	// instead of computing them like exportSTL does
	static std::string BuildSTL(const Triangle* tris, size_t numTris, bool zeroNormals = false);
	static bool WriteSTL(const std::filesystem::path& out, const Triangle* tris, size_t numTris, bool zeroNormals = false);
};

// Respawn physics collision of one model per collision detail level (model.cpp, used by rsxlib).
struct ModelPhysicsDetails_t
{
	CollisionModel_t detail[2]; // detail[1] empty: no own detail 1 part, the game uses detail 0's part
	bool merged = false;        // header without detail parts: every part merged into detail[0]
};

class CAsset;
// false when the asset is not a post-loaded model or has no respawn physics collision
bool Model_GetRespawnPhysics(CAsset* const asset, ModelPhysicsDetails_t& out);

// Per axis the node stores the four children's mins first, then their four maxs
// (engine CollBvh4Node_s minMax[axis][2][4]); decode = origin + float(q << 16) * decodeScale.
struct dbvhaxis_t
{
	short minChild[4];
	short maxChild[4];
};
static_assert(sizeof(dbvhaxis_t) == 16);

enum dbvhchildtype_e
{
	NODE,
	NO_CHILD,
	INVALID = 2,
	UNK_3,
	PRIM_TRI,         // triangle primitive using float3 verts
	PRIM_TRI_PACKED,  // triangle primitive using int16 verts (CollPackedPos_s)
	PRIM_QUAD,        // quad primitive using float3 verts
	PRIM_QUAD_PACKED, // quad primitive using int16 verts (CollPackedPos_s)
	UNK_8,            // convex hull: own origin/decodeScale + packed verts, then tri/quad lists
	STATIC_PROP,      // dword: prop index in bits 0-23, bit 31 forces collision detail 1
	HEIGHTFIELD,      // CollLeafHeightfieldPatch_s, world (worldspawn) only, data in lumps 0x15/0x16
};

struct dbvhleaf_poly_t
{
	uint32_t unk : 12;
	uint32_t polyCount : 4; // +1
	uint32_t baseVertexOffset : 16; // used when the leaf refers to verts beyond an index of 1024
};

// type 3 elements
struct dbvhsubleaf_t
{
	uint8_t cmIndex;
	uint8_t primitiveType;
	uint16_t length; // in dwords
};

// type 8 leaf
struct dbvhtype8_t
{
	uint8_t vertexCount;
	uint8_t faceCount;
	uint8_t triCount;
	uint8_t quadCount;
	Vector origin;
	float decodeScale;
};

struct dbvhtri_t
{
	uint32_t vertAIndex : 11;
	uint32_t vertBIndex : 9;
	uint32_t vertCIndex : 9;
	uint32_t edgeMask : 3;
};


struct dbvhquad_t
{
	uint32_t vertAIndex : 10;
	uint32_t vertBIndex : 9;
	uint32_t vertCIndex : 9;
	uint32_t edgeMask : 4;
};

// LUMP_BVH_NODES (18 - 0x0012)
struct dbvhnode_t
{
	dbvhaxis_t x;
	dbvhaxis_t y;
	dbvhaxis_t z;

	uint32_t cmIndex : 8; // 8-bit index into 32-bit collision mask array
	uint32_t index0 : 24;

	uint32_t pad : 8;
	uint32_t index1 : 24;

	uint32_t child0Type : 4;
	uint32_t child1Type : 4;
	uint32_t index2 : 24;

	uint32_t child2Type : 4;
	uint32_t child3Type : 4;
	uint32_t index3 : 24;
};

struct BVHModel_t
{
	const dbvhnode_t* nodes;
	const Vector* verts;
	const PackedVector* packedVerts;
	const char* leafs;
	const uint32_t* masks;
	const Vector* origin;
	float scale;
	uint32_t maskFilter;
	bool filterExclusive;
	bool filterAND;
};

extern void Coll_HandleNodeChildType(CollisionModel_t& colModel, uint32_t contents, int parentNodeIndex, int nodeType, int index, const BVHModel_t* pModel);

// raw bytes of one bsp lump
struct BSPLumpView_t
{
	const char* data = nullptr;
	size_t size = 0;
};

// world collision lumps of a bsp (rsxlib passes the client .bsp_lump contents)
struct WorldCollisionLumps_t
{
	BSPLumpView_t models;       // 000E dmodel_t[], 64 bytes each
	BSPLumpView_t masks;        // 0010 contents masks (u32)
	BSPLumpView_t nodes;        // 0012 dbvhnode_t[], 64 bytes each
	BSPLumpView_t leafs;        // 0013 leaf data (u32 stream)
	BSPLumpView_t heightfields; // 0015, 40 bytes each
	BSPLumpView_t heights;      // 0016 height samples (u8)
};

// Worldspawn heightfield terrain (child type 10, the engine's CollHeightfield_PatchIter base polys, no skirts).
// Port of tools/bvh_decode.py, computed in double like the python version so both write identical STLs.
// Appends the triangles in BVH walk order (world space, contents = mask of the node / bundle entry);
// hole triangles are left out and counted in *outHoleTris. Returns false when the worldspawn tree is unreadable.
bool Coll_DecodeWorldHeightfields(const WorldCollisionLumps_t& lumps, std::vector<Triangle>& out, size_t* outHoleTris);