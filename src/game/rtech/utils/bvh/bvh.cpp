
#include "pch.h"
#include "bvh.h"

//BEGIN_NAMESPACE(apex)

static void R_ParseBVHNode(CollisionModel_t& colModel, const int nodeIndex, const BVHModel_t* pModel);

//inline std::map<uint32_t, int> s_MaskMap{};

static void Coll_ParseTriLeaf4(CollisionModel_t& colModel, const dbvhleaf_poly_t* pLeaf, const Vector* pVertices, const uint32_t contents)
{
	const dbvhtri_t* triData = reinterpret_cast<const dbvhtri_t*>(&pLeaf[1]);

	int baseVert = pLeaf->baseVertexOffset << 10;

	for (uint32_t i = 0; i < pLeaf->polyCount + 1; ++i)
	{
		const dbvhtri_t& tri = triData[i];

		baseVert += tri.vertAIndex;

		Triangle t{ pVertices[baseVert], pVertices[baseVert + 1 + tri.vertBIndex], pVertices[baseVert + 1 + tri.vertCIndex] };

		t.flags = contents;

		colModel.tris.emplace_back(t);
	}
}

static void Coll_ParseTriPackedLeaf5(CollisionModel_t& colModel, const dbvhleaf_poly_t* pLeaf, const PackedVector* pVertices, const uint32_t contents, const float scale, const Vector& origin)
{
	const dbvhtri_t* triData = reinterpret_cast<const dbvhtri_t*>(&pLeaf[1]);

	int baseVert = pLeaf->baseVertexOffset << 10;

	for (uint32_t i = 0; i < pLeaf->polyCount + 1; ++i)
	{
		const dbvhtri_t& tri = triData[i];

		baseVert += tri.vertAIndex;

		Triangle t{
			pVertices[baseVert].Decode(origin, scale),
			pVertices[baseVert + 1 + tri.vertBIndex].Decode(origin, scale),
			pVertices[baseVert + 1 + tri.vertCIndex].Decode(origin, scale),
		};

		t.flags = contents;

		colModel.tris.emplace_back(t);
	}
}

static void Coll_ParseQuadLeaf6(CollisionModel_t& colModel, const dbvhleaf_poly_t* pLeaf, const Vector* pVertices, const uint32_t contents)
{
	const dbvhquad_t* quadData = reinterpret_cast<const dbvhquad_t*>(&pLeaf[1]);

	int baseVert = pLeaf->baseVertexOffset << 10;

	for (uint32_t i = 0; i < pLeaf->polyCount + 1; ++i)
	{
		const dbvhquad_t& quad = quadData[i];

		baseVert += quad.vertAIndex;

		Quad q{};

		q.a = pVertices[baseVert];
		q.b = pVertices[baseVert + 1 + quad.vertBIndex];
		q.c = pVertices[baseVert + 1 + quad.vertCIndex];

		q.d = Vector(
			q.a.x + (q.b.x - q.a.x) + (q.c.x - q.a.x),
			q.a.y + (q.b.y - q.a.y) + (q.c.y - q.a.y),
			q.a.z + (q.b.z - q.a.z) + (q.c.z - q.a.z)
		);

		q.flags = contents;

		colModel.quads.emplace_back(q);
	}
}

static void Coll_ParseQuadPackedLeaf7(CollisionModel_t& colModel, const dbvhleaf_poly_t* pLeaf, const PackedVector* pVertices, const uint32_t contents, const float scale, const Vector& origin)
{
	const dbvhquad_t* quadData = reinterpret_cast<const dbvhquad_t*>(&pLeaf[1]);

	int baseVert = pLeaf->baseVertexOffset << 10;

	for (uint32_t i = 0; i < pLeaf->polyCount + 1; ++i)
	{
		const dbvhquad_t& quad = quadData[i];

		baseVert += quad.vertAIndex;

		Quad q{};

		q.a = pVertices[baseVert].Decode(origin, scale);
		q.b = pVertices[baseVert + 1 + quad.vertBIndex].Decode(origin, scale);
		q.c = pVertices[baseVert + 1 + quad.vertCIndex].Decode(origin, scale);

		q.d = Vector(
			q.a.x + (q.b.x - q.a.x) + (q.c.x - q.a.x),
			q.a.y + (q.b.y - q.a.y) + (q.c.y - q.a.y),
			q.a.z + (q.b.z - q.a.z) + (q.c.z - q.a.z)
		);

		q.flags = contents;

		colModel.quads.emplace_back(q);
	}
}

static void Coll_ParseLeaf8(CollisionModel_t& colModel, const dbvhtype8_t* pLeaf, uint32_t contents, const BVHModel_t* /*pModel*/)
{
	const PackedVector* packedVertices = reinterpret_cast<const PackedVector*>(&pLeaf[1]);
	// Ignore the faces, no-one loves them!

	int offset = (sizeof(PackedVector) * pLeaf->vertexCount + 3 * pLeaf->faceCount + 3) / 4;

	const int* nodeIndex = reinterpret_cast<const int*>(&pLeaf[1]);
	for (int i = 0; i < pLeaf->triCount; ++i)
	{
		const dbvhleaf_poly_t* pTri = reinterpret_cast<const dbvhleaf_poly_t*>(nodeIndex + offset);

		Coll_ParseTriPackedLeaf5(colModel, pTri, packedVertices, contents, pLeaf->decodeScale, pLeaf->origin);
		offset += (sizeof(dbvhleaf_poly_t) + (pTri->polyCount + 1) * sizeof(dbvhtri_t)) / 4;
	}

	for (int i = 0; i < pLeaf->quadCount; ++i)
	{
		const dbvhleaf_poly_t* pQuad = reinterpret_cast<const dbvhleaf_poly_t*>(nodeIndex + offset);

		Coll_ParseQuadPackedLeaf7(colModel, pQuad, packedVertices, contents, pLeaf->decodeScale, pLeaf->origin);
		offset += (sizeof(dbvhleaf_poly_t) + (pQuad->polyCount + 1) * sizeof(dbvhquad_t)) / 4;
	}
}


void Coll_HandleNodeChildType(CollisionModel_t& colModel, const uint32_t contents, const int /*parentNodeIndex*/, const int nodeType, const int index, const BVHModel_t* pModel)
{
	//s_MaskMap[contents]++;

	if (nodeType != dbvhchildtype_e::NODE && nodeType != dbvhchildtype_e::UNK_3)
	{
		const uint32_t mask = (contents & pModel->maskFilter);
		const bool inFilter = pModel->filterAND ? mask == pModel->maskFilter : mask != 0;

		const bool skip = pModel->filterExclusive ? inFilter : !inFilter;

		if (skip)
		{
			//printf("Blocked node with contents %x, filter %x.\n", contents, pModel->maskFilter);
			return;
		}
	}

	switch (nodeType)
	{
	case dbvhchildtype_e::NO_CHILD: // 1
	case dbvhchildtype_e::INVALID:  // 2, the engine skips it as well
		break;
	case dbvhchildtype_e::NODE: // 0
	{
		R_ParseBVHNode(colModel, index, pModel);

		break;
	}
	case dbvhchildtype_e::UNK_3:
	{
		const int* pLeaf = reinterpret_cast<const int*>(&pModel->leafs[index * 4]);
		const int numLeaves = *pLeaf;

		int leafDataOffset = 1 + numLeaves;

		for (int i = 0; i < numLeaves; ++i)
		{
			const dbvhsubleaf_t* pSubLeaf = reinterpret_cast<const dbvhsubleaf_t*>(&pLeaf[i + 1]);
			const uint32_t contentMask = pModel->masks[pSubLeaf->cmIndex];

			Coll_HandleNodeChildType(colModel, contentMask, -1, pSubLeaf->primitiveType, index + leafDataOffset, pModel);
			leafDataOffset += pSubLeaf->length;
		}

		break;
	}
	case dbvhchildtype_e::PRIM_TRI:
	{
		const dbvhleaf_poly_t* pLeaf = reinterpret_cast<const dbvhleaf_poly_t*>(&pModel->leafs[index * 4]);
		Coll_ParseTriLeaf4(colModel, pLeaf, pModel->verts, contents);

		break;
	}
	case dbvhchildtype_e::PRIM_TRI_PACKED:
	{
		const dbvhleaf_poly_t* pLeaf = reinterpret_cast<const dbvhleaf_poly_t*>(&pModel->leafs[index * 4]);
		Coll_ParseTriPackedLeaf5(colModel, pLeaf, pModel->packedVerts, contents, pModel->scale, *pModel->origin);

		break;
	}
	case dbvhchildtype_e::PRIM_QUAD:
	{
		const dbvhleaf_poly_t* pLeaf = reinterpret_cast<const dbvhleaf_poly_t*>(&pModel->leafs[index * 4]);
		Coll_ParseQuadLeaf6(colModel, pLeaf, pModel->verts, contents);

		break;
	}
	case dbvhchildtype_e::PRIM_QUAD_PACKED:
	{
		const dbvhleaf_poly_t* pLeaf = reinterpret_cast<const dbvhleaf_poly_t*>(&pModel->leafs[index * 4]);
		Coll_ParseQuadPackedLeaf7(colModel, pLeaf, pModel->packedVerts, contents, pModel->scale, *pModel->origin);

		break;
	}
	case dbvhchildtype_e::UNK_8:
	{
		const dbvhtype8_t* pLeaf = reinterpret_cast<const dbvhtype8_t*>(&pModel->leafs[index * 4]);
		Coll_ParseLeaf8(colModel, pLeaf, contents, pModel);

		break;
	}
	//case dbvhchildtype_e::STATIC_PROP:
	//{
	//	// TODO, needs rpak access + rmdl parsing
	//	break;
	//}
	default:
		printf("Unhandled bvh node child type %u\n", nodeType);
	}
}


static void R_ParseBVHNode(CollisionModel_t& colModel, int nodeIndex, const BVHModel_t* pModel)
{
	const dbvhnode_t* startNode = &pModel->nodes[nodeIndex];
	const uint32_t contents = pModel->masks[startNode->cmIndex];

	Coll_HandleNodeChildType(colModel, contents, nodeIndex, startNode->child0Type, startNode->index0, pModel);
	Coll_HandleNodeChildType(colModel, contents, nodeIndex, startNode->child1Type, startNode->index1, pModel);
	Coll_HandleNodeChildType(colModel, contents, nodeIndex, startNode->child2Type, startNode->index2, pModel);
	Coll_HandleNodeChildType(colModel, contents, nodeIndex, startNode->child3Type, startNode->index3, pModel);
}


#pragma pack(push, 1)
struct stlheader_t
{
	char caption[80];
	unsigned int numTris;
};

struct stltri_t
{
	Vector nml;
	Vector a;
	Vector b;
	Vector c;
	unsigned short flags;
};

#pragma pack(pop)

inline Vector normal(Vector p1, Vector p2, Vector p3) {
	float x = (p2.y - p1.y) * (p3.z - p1.z) - (p3.y - p1.y) * (p2.z - p1.z);
	float y = (p2.z - p1.z) * (p3.x - p1.x) - (p2.x - p1.x) * (p3.z - p1.z);
	float z = (p2.x - p1.x) * (p3.y - p1.y) - (p3.x - p1.x) * (p2.y - p1.y);

	float len = sqrtf(x * x + y * y + z * z);
	return Vector(x / len, y / len, z / len);
}

void CollisionModel_t::GetTriangles(std::vector<Triangle>& out) const
{
	out.reserve(out.size() + this->tris.size() + this->quads.size() * 2);

	for (const Triangle& tri : this->tris)
		out.emplace_back(tri);

	for (const Quad& quad : this->quads)
	{
		out.emplace_back(Triangle{ quad.a, quad.b, quad.c, quad.flags });
		out.emplace_back(Triangle{ quad.b, quad.d, quad.c, quad.flags });
	}
}

std::string CollisionModel_t::BuildSTL(const Triangle* const tris, const size_t numTris, const bool zeroNormals)
{
	const size_t stlFileSize = sizeof(stlheader_t) + (sizeof(stltri_t) * numTris);
	std::string stlBuf(stlFileSize, '\0');

	stlheader_t* pStlHeader = reinterpret_cast<stlheader_t*>(stlBuf.data());
	stltri_t* pStlTris = reinterpret_cast<stltri_t*>(&pStlHeader[1]);

	for (size_t i = 0; i < numTris; i++)
	{
		const Triangle& tri = tris[i];
		stltri_t& stlTri = pStlTris[i];

		stlTri.nml = zeroNormals ? Vector(0.f, 0.f, 0.f) : normal(tri.a, tri.b, tri.c);
		stlTri.a = tri.a;
		stlTri.b = tri.b;
		stlTri.c = tri.c;
		stlTri.flags = 0;
	}

	memset(stlBuf.data(), 0, sizeof(stlheader_t));
	pStlHeader->numTris = (unsigned int)numTris;

	return stlBuf;
}

bool CollisionModel_t::WriteSTL(const std::filesystem::path& outPath, const Triangle* const tris, const size_t numTris, const bool zeroNormals)
{
	std::ofstream out(outPath, std::ios::out | std::ios::binary);

	if (!out.is_open())
		return false;

	const std::string stlBuf = BuildSTL(tris, numTris, zeroNormals);
	out.write(stlBuf.data(), stlBuf.size());

	return !out.fail();
}

bool CollisionModel_t::exportSTL(const std::filesystem::path& outPath)
{
	// They seem to not be in the right spot yet, so might not want to export for now
	//bool include_packed = false;

	std::vector<Triangle> allTris;
	GetTriangles(allTris);

	return WriteSTL(outPath, allTris.data(), allTris.size());
}

//
// World heightfield terrain (port of tools/bvh_decode.py World._heightfield / walk)
//
namespace
{
	constexpr int s_bvhChildNode = 0;
	constexpr int s_bvhChildNone = 1;
	constexpr int s_bvhChildSkip = 2;
	constexpr int s_bvhChildBundle = 3;
	constexpr int s_bvhChildHeightfield = 10;

	struct WorldHeightfield_t
	{
		double origin[3];
		double scale[3];
		size_t heightsBegin; // into lump 0016
		size_t heightsCount; // samples available (the python slice clamps at the lump end)
	};

	class CWorldHeightfieldDecoder
	{
	public:
		CWorldHeightfieldDecoder(const WorldCollisionLumps_t& lumps, std::vector<Triangle>& out) : m_lumps(lumps), m_out(out), m_holes(0), m_bvhNode(0), m_bvhLeaf(0) {};

		bool Run(size_t* const outHoleTris)
		{
			if (!Read(m_lumps.models, 32, m_bvhNode) || !Read(m_lumps.models, 36, m_bvhLeaf))
				return false;

			// lump 0015: origin, scale, u16 dims[2], u32 heightCount; each takes the next heightCount samples of 0016
			size_t pos = 0;
			for (size_t o = 0; o + 40 <= m_lumps.heightfields.size; o += 40)
			{
				WorldHeightfield_t& hf = m_heightfields.emplace_back();

				float v[6];
				memcpy(v, m_lumps.heightfields.data + o, sizeof(v));
				for (int a = 0; a < 3; a++)
				{
					hf.origin[a] = v[a];
					hf.scale[a] = v[3 + a];
				}

				uint32_t count = 0;
				Read(m_lumps.heightfields, o + 28, count);

				hf.heightsBegin = pos;
				hf.heightsCount = pos < m_lumps.heights.size ? std::min<size_t>(count, m_lumps.heights.size - pos) : 0;
				pos += count;
			}

			// depth-first over the worldspawn tree, same order as World.walk
			std::vector<uint32_t> stack{ 0u };
			std::unordered_set<uint32_t> seen;

			while (!stack.empty())
			{
				const uint32_t k = stack.back();
				stack.pop_back();

				if (!seen.insert(k).second)
					continue;

				const size_t off = (static_cast<size_t>(m_bvhNode) + k) * 64;
				uint32_t w[4];
				if (off + 64 > m_lumps.nodes.size)
					return false;
				memcpy(w, m_lumps.nodes.data + off + 48, sizeof(w));

				const uint32_t contents = Mask(w[0] & 0xFF);
				const uint32_t idx[4] = { w[0] >> 8, w[1] >> 8, w[2] >> 8, w[3] >> 8 };
				const int ty[4] = { static_cast<int>(w[2] & 0xF), static_cast<int>((w[2] >> 4) & 0xF), static_cast<int>(w[3] & 0xF), static_cast<int>((w[3] >> 4) & 0xF) };

				for (int c = 0; c < 4; c++)
				{
					if (ty[c] == s_bvhChildNone || ty[c] == s_bvhChildSkip)
						continue;

					if (ty[c] == s_bvhChildHeightfield || ty[c] == s_bvhChildBundle)
						DecodeChild(idx[c], ty[c], contents, 0);

					if (ty[c] == s_bvhChildNode)
						stack.push_back(idx[c]);
				}
			}

			if (outHoleTris)
				*outHoleTris = m_holes;

			return true;
		}

	private:
		template <typename T>
		static bool Read(const BSPLumpView_t& lump, const size_t offset, T& value)
		{
			if (!lump.data || offset > lump.size || lump.size - offset < sizeof(T))
				return false;

			memcpy(&value, lump.data + offset, sizeof(T));
			return true;
		}

		uint32_t Mask(const uint32_t index) const
		{
			uint32_t mask = 0;
			Read(m_lumps.masks, static_cast<size_t>(index) * 4, mask);
			return mask;
		}

		// leaf = index relative to the model's bvhLeaf, as in World.decode_child
		void DecodeChild(const uint32_t leaf, const int type, const uint32_t contents, const int depth)
		{
			const size_t base = static_cast<size_t>(m_bvhLeaf) + leaf;

			if (type == s_bvhChildBundle)
			{
				uint32_t count = 0;
				if (depth > 8 || !Read(m_lumps.leafs, base * 4, count))
					return;

				uint32_t o = 1 + count;
				for (uint32_t s = 0; s < count; s++)
				{
					// u8 contents mask index, u8 primitive type, u16 length in dwords
					uint32_t entry = 0;
					if (!Read(m_lumps.leafs, (base + 1 + s) * 4, entry))
						return;

					DecodeChild(leaf + o, static_cast<int>((entry >> 8) & 0xFF), Mask(entry & 0xFF), depth + 1);
					o += entry >> 16;
				}
			}
			else if (type == s_bvhChildHeightfield)
			{
				Heightfield(base, contents);
			}
		}

		// type 10, CollLeafHeightfieldPatch_s (40 bytes): u16 coord[2], u8 dims[2], u8 (bit 0 triangulateTopToBottom,
		// bits 1-7 heightfield index), u8 quadsPerPlane, float maxVerticalError, u32 heightDataOffset,
		// float heightBias, float heightScale, ... Sample 0 = hole.
		void Heightfield(const size_t dw, const uint32_t contents)
		{
			const size_t b = dw * 4;

			uint16_t coord[2];
			uint8_t dims[2], bits, qpp;
			uint32_t heightOffset;
			float bias, heightScale;

			if (!Read(m_lumps.leafs, b, coord) || !Read(m_lumps.leafs, b + 4, dims) || !Read(m_lumps.leafs, b + 6, bits) || !Read(m_lumps.leafs, b + 7, qpp)
				|| !Read(m_lumps.leafs, b + 12, heightOffset) || !Read(m_lumps.leafs, b + 16, bias) || !Read(m_lumps.leafs, b + 20, heightScale))
				return;

			if ((bits >> 1) >= m_heightfields.size() || qpp == 0)
				return;

			const WorldHeightfield_t& h = m_heightfields[bits >> 1];
			const unsigned char* const heights = h.heightsCount ? reinterpret_cast<const unsigned char*>(m_lumps.heights.data) + h.heightsBegin : nullptr;

			const int64_t planesX = FloorDiv(static_cast<int64_t>(dims[0]) - 1, qpp);
			const int64_t planesY = FloorDiv(static_cast<int64_t>(dims[1]) - 1, qpp);
			const int64_t spr = planesX + 1;

			const double sx = qpp * h.scale[0];
			const double sy = qpp * h.scale[1];
			const double ox = coord[0] * h.scale[0] + h.origin[0];
			const double oy = coord[1] * h.scale[1] + h.origin[1];

			auto sample = [&](const int64_t i) -> int { return i >= 0 && static_cast<uint64_t>(i) < h.heightsCount ? heights[i] : 0; };
			auto z = [&](const int64_t i) -> double { const int v = sample(i); return v == 0 ? 0.0 : static_cast<double>(v - 1) * static_cast<double>(heightScale) + static_cast<double>(bias); };
			// (bottom or top sample is a hole) << (bottom sample is a hole), as in the engine
			auto rowHole = [&](const int64_t i) -> int { return static_cast<int>(sample(i) == 0 || sample(i + spr) == 0) << static_cast<int>(sample(i) == 0); };

			// literal port of the iterator: a triangle strip per row, P0 = gridPos[0], P2 = gridPos[1],
			// the new vertex P1 alternates between the bottom row and the top row
			int64_t s = heightOffset;
			double gp0[3] = { ox, oy, z(s) };
			double gp1[3] = { ox, oy + sy, z(s + spr) };
			int hole = rowHole(s);
			s += 1;

			int side = bits & 1; // triangulateTopToBottom: start with the bottom-right vertex
			const int64_t trisPerRow = 2 * planesX;
			const int64_t numPolys = planesY * trisPerRow;
			int64_t row = 0;

			for (int64_t poly = 0; poly < numPolys; poly++)
			{
				const int64_t i = side ? s : s + spr;
				const double* const g = side ? gp0 : gp1;
				const double newVert[3] = { g[0] + sx, g[1], z(i) };

				if (sample(i) == 0)
					hole |= 3;

				if (hole != 0)
					m_holes++;
				else
					m_out.emplace_back(Triangle{ ToVector(gp0), ToVector(newVert), ToVector(gp1), contents });

				hole = hole ? hole - 1 : 0;
				s += poly & 1;

				double* const dst = side ? gp0 : gp1;
				memcpy(dst, newVert, sizeof(newVert));

				side ^= 1;

				if (poly + 1 == trisPerRow * (row + 1) && row + 1 < planesY)
				{
					gp0[0] = ox; gp0[1] = gp0[1] + sy; gp0[2] = z(s);
					gp1[0] = ox; gp1[1] = gp1[1] + sy; gp1[2] = z(s + spr);
					hole = rowHole(s);
					row++;
					s++;
				}
			}
		}

		static int64_t FloorDiv(const int64_t a, const int64_t b)
		{
			int64_t q = a / b;
			if ((a % b != 0) && ((a < 0) != (b < 0)))
				q--;
			return q;
		}

		static Vector ToVector(const double* const v)
		{
			return Vector(static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]));
		}

		const WorldCollisionLumps_t& m_lumps;
		std::vector<Triangle>& m_out;
		std::vector<WorldHeightfield_t> m_heightfields;
		size_t m_holes;
		uint32_t m_bvhNode;
		uint32_t m_bvhLeaf;
	};
}

bool Coll_DecodeWorldHeightfields(const WorldCollisionLumps_t& lumps, std::vector<Triangle>& out, size_t* const outHoleTris)
{
	CWorldHeightfieldDecoder decoder(lumps, out);
	return decoder.Run(outHoleTris);
}

bool CollisionModel_t::exportOBJ(const std::filesystem::path& outFile)
{
	std::ofstream out(outFile, std::ios::out | std::ios::binary);

	if (!out.is_open())
		return false;

	out << "# " << this->tris.size() << " tris\no tris\n";

	printf("Writing tris...\n");
	for (Triangle& tri : this->tris)
	{
		out
			<< "v " << tri.a.x << " " << tri.a.y << " " << tri.a.z << "\n"
			<< "v " << tri.b.x << " " << tri.b.y << " " << tri.b.z << "\n"
			<< "v " << tri.c.x << " " << tri.c.y << " " << tri.c.z << "\n"
			<< "f -3 -2 -1\n";
	}

	out << "\n# " << this->quads.size() << " quads\no quads\n";

	printf("Writing quads...\n");
	for (Quad& quad : this->quads)
	{
		out
			<< "v " << quad.a.x << " " << quad.a.y << " " << quad.a.z << "\n"
			<< "v " << quad.b.x << " " << quad.b.y << " " << quad.b.z << "\n"
			<< "v " << quad.c.x << " " << quad.c.y << " " << quad.c.z << "\n"
			<< "v " << quad.d.x << " " << quad.d.y << " " << quad.d.z << "\n"
			<< "f -3 -4 -2 -1\n";
	}

	return !out.fail();
}

//END_NAMESPACE()