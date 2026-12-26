// The groom readers (.hair, .groom, Alembic) on damaged files.
//
// Properties and their reasons (HairFileReader.h, GroomFile.h, AlembicGroomReader.h):
//  - a random .hair file, written here from the format's description, reads back; a built groom saves and loads back to the same file;
//  - a cut file is refused with an error, and a failed load leaves the groom empty;
//  - a groom that is accepted is consistent (ValidateGroomSource, ValidateBuiltGroom); a .groom's arrays are the file's own bytes;
//  - no count in a file asks for memory the file cannot fill.
// Mutation each would catch: thickness read where transparency is; the array bound checked with offset + bytes that wraps; the groom
// filled before the last check and not cleared.

#include "pfiles_support.h"

#include "ORGHair/AlembicGroomReader.h"
#include "ORGHair/GroomBuilder.h"
#include "ORGHair/GroomFile.h"
#include "ORGHair/GroomSource.h"
#include "ORGHair/HairFileReader.h"
#include "ORGHair/ProceduralGroom.h"

#include <Alembic/Abc/All.h>
#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>

using namespace pfiles;
namespace hair = org::hair;

namespace {
bool Same(const hair::Float3& a, const hair::Float3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool Same(const std::vector<hair::Float3>& a, const std::vector<hair::Float3>& b)
{
	return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) { return Same(x, y); });
}

// ---- .hair: "HAIR", strands, points, flags, default segments, thickness, transparency, colour, 88 bytes of text; then the arrays ----

struct HairFile {
	Bytes bytes;
	hair::GroomSource groom;
};

HairFile AnyHairFile(Random& random, std::size_t mostStrands)
{
	HairFile file;
	const auto strands = static_cast<std::uint32_t>(random.Between(1, mostStrands));
	const bool segments = random.Chance(60), thickness = random.Chance(50), transparency = random.Chance(50), colour = random.Chance(50);
	const auto defaultSegments = static_cast<std::uint32_t>(random.Between(1, 6));
	const float defaultThickness = random.Unit();
	std::vector<std::uint16_t> counts(strands, static_cast<std::uint16_t>(defaultSegments));
	if (segments) for (auto& count : counts) count = static_cast<std::uint16_t>(random.Between(1, 6));
	auto& groom = file.groom;
	groom.strandPointOffsets.push_back(0);
	for (const auto count : counts) groom.strandPointOffsets.push_back(groom.strandPointOffsets.back() + count + 1u);
	const std::uint32_t points = groom.strandPointOffsets.back();
	const auto any = [&] { return random.Unit() * 20.0f - 10.0f; };
	for (std::uint32_t i = 0; i < points; ++i) {
		groom.positions.push_back({ any(), any(), any() });
		groom.widths.push_back(thickness ? random.Unit() : defaultThickness);
		if (colour) groom.colors.push_back({ random.Unit(), random.Unit(), random.Unit() });
	}
	Bytes& out = file.bytes;
	PutText(out, "HAIR");
	Put(out, strands), Put(out, points);
	Put(out, (segments ? 1u : 0u) | 2u | (thickness ? 4u : 0u) | (transparency ? 8u : 0u) | (colour ? 16u : 0u));
	Put(out, defaultSegments), Put(out, defaultThickness), Put(out, 0.0f), Put(out, 1.0f), Put(out, 1.0f), Put(out, 1.0f);
	out.resize(128, 0);
	if (segments) for (const auto count : counts) Put(out, count);
	for (const auto& position : groom.positions) Put(out, position);
	if (thickness) for (const float width : groom.widths) Put(out, width);
	if (transparency) for (std::uint32_t i = 0; i < points; ++i) Put(out, random.Unit());
	if (colour) for (const auto& value : groom.colors) Put(out, value);
	return file;
}

// The load of a damaged file, for .hair and Alembic.
template<class Load>
std::string CheckLoad(const fs::path& path, const Bytes& bytes, bool cut, bool mayAcceptCut, Load&& load)
{
	WriteFile(path, bytes);
	hair::GroomSource groom;
	groom.positions.resize(3);
	std::string error;
	if (!load(path, groom, &error)) {
		if (error.empty()) return "a refusal without an error";
		return groom.StrandCount() != 0 || !groom.positions.empty() ? "a refusal with a groom left behind" : "";
	}
	if (cut && !mayAcceptCut) return "a groom from a cut file";
	const std::string invalid = hair::ValidateGroomSource(groom);
	return invalid.empty() ? "" : "an accepted groom that is not consistent: " + invalid;
}

void PrepareHair(Context& context)
{
	const fs::path path = context.root / "a.hair";
	const auto trip = [path](std::uint64_t seed) -> std::string {
		Random random(seed);
		const HairFile file = AnyHairFile(random, 30);
		WriteFile(path, file.bytes);
		hair::GroomSource got;
		std::string error;
		if (!hair::LoadHairFile(path, got, &error)) return "a refusal: " + error;
		return got.strandPointOffsets == file.groom.strandPointOffsets && Same(got.positions, file.groom.positions) && got.widths == file.groom.widths &&
			Same(got.colors, file.groom.colors) ? "" : "another groom";
	};
	const std::string control = trip(context.seed);
	if (!context.Control(control.empty(), "a .hair file reads back " + control)) return;
	for (std::uint32_t i = 0; i < context.count; ++i) {
		const std::uint64_t seed = context.random.Next();
		context.Add(Format(".hair file of seed %llu", static_cast<unsigned long long>(seed)), 1 << 16, [trip, seed] { return trip(seed); });
	}
	const HairFile file = AnyHairFile(context.random, 6);
	context.AddDamaged(".hair", file.bytes, 40, [path](const Bytes& bytes, const Damage& damage) {
		return CheckLoad(path, bytes, damage.type == Damage::Type::Truncate, false,
			[](const fs::path& from, hair::GroomSource& groom, std::string* error) { return hair::LoadHairFile(from, groom, error); });
	});
}

void PrepareGroom(Context& context)
{
	const fs::path path = context.root / "a.groom", again = context.root / "again.groom";
	const auto trip = [path, again](std::uint64_t seed, std::uint32_t most) -> std::string {
		Random random(seed);
		hair::ProceduralGroomSettings settings;
		settings.strandCount = static_cast<std::uint32_t>(random.Between(1, most));
		settings.pointsPerStrand = static_cast<std::uint32_t>(random.Between(2, 17));
		settings.seed = static_cast<std::uint32_t>(random.Next());
		hair::BuiltGroom built, loaded;
		std::string error;
		if (!hair::BuildGroom(hair::GenerateGroomOnSphereCap(settings), nullptr, hair::GroomBuildSettings{}, built, &error)) return "a groom that does not build: " + error;
		if (!hair::SaveGroomFile(path, built, &error)) return "a failed save: " + error;
		if (!hair::LoadGroomFile(path, loaded, &error)) return "a refusal: " + error;
		if (loaded.strands.size() != built.strands.size() || loaded.points.size() != built.points.size() || !Same(loaded.boundsMin, built.boundsMin) ||
			!Same(loaded.guideRestPoints, built.guideRestPoints) || loaded.guideStrandIndices != built.guideStrandIndices)
			return "another groom";
		if (!hair::SaveGroomFile(again, loaded, &error)) return "a failed second save: " + error;
		return ReadFile(path) == ReadFile(again) ? "" : "another file from the loaded groom";
	};
	const std::string control = trip(context.seed, 4);
	if (!context.Control(control.empty(), "a .groom file reads back " + control)) return;
	const Bytes valid = ReadFile(path);
	for (std::uint32_t i = 0; i < context.count / 10; ++i) {
		const std::uint64_t seed = context.random.Next();
		context.Add(Format(".groom file of seed %llu", static_cast<unsigned long long>(seed)), 1 << 22, [trip, seed] { return trip(seed, 300); });
	}
	context.AddDamaged(".groom", valid, sizeof(hair::GroomFileHeader), [path, again](const Bytes& bytes, const Damage& damage) -> std::string {
		WriteFile(path, bytes);
		hair::BuiltGroom groom;
		std::string error;
		if (!hair::LoadGroomFile(path, groom, &error)) {
			if (error.empty()) return "a refusal without an error";
			return groom.strands.empty() && groom.points.empty() ? "" : "a refusal with a groom left behind";
		}
		if (damage.type == Damage::Type::Truncate) return "a groom from a cut file";
		if (const std::string invalid = hair::ValidateBuiltGroom(groom); !invalid.empty()) return "an accepted groom that is not valid: " + invalid;
		if (damage.type == Damage::Type::Extend || damage.at < sizeof(hair::GroomFileHeader)) return {};
		if (!hair::SaveGroomFile(again, groom, &error)) return "a groom that does not save: " + error;
		const Bytes saved = ReadFile(again);
		constexpr std::ptrdiff_t kHeader = sizeof(hair::GroomFileHeader);
		return saved.size() == bytes.size() && std::equal(saved.begin() + kHeader, saved.end(), bytes.begin() + kHeader) ? "" : "arrays that are not the file's";
	});
}

void PrepareAlembic(Context& context)
{
	const fs::path path = context.root / "a.abc";
	namespace Abc = Alembic::Abc;
	namespace AbcGeom = Alembic::AbcGeom;
	{
		Abc::OArchive archive(Alembic::AbcCoreOgawa::WriteArchive(), path.string());
		AbcGeom::OCurves curves(archive.getTop(), "strands");
		std::vector<Imath::V3f> points;
		std::vector<std::int32_t> counts;
		for (int strand = 0; strand < 5; ++strand) {
			counts.push_back(3 + strand);
			for (int i = 0; i < counts.back(); ++i) points.push_back({ static_cast<float>(strand), 2.0f * static_cast<float>(i), context.random.Unit() });
		}
		curves.getSchema().set(AbcGeom::OCurvesSchema::Sample(Abc::P3fArraySample(points), Abc::Int32ArraySample(counts), AbcGeom::kLinear, AbcGeom::kNonPeriodic));
		const std::vector<std::int32_t> ids{ 0, 1, 0, 1, 2 };
		AbcGeom::OInt32GeomParam groups(curves.getSchema().getArbGeomParams(), "groom_group_id", false, AbcGeom::kUniformScope, 1);
		groups.set(AbcGeom::OInt32GeomParam::Sample(Abc::Int32ArraySample(ids), AbcGeom::kUniformScope));
	}
	const auto intact = std::make_shared<hair::GroomSource>();
	std::string error;
	if (!context.Control(hair::LoadAlembicGroom(path, {}, *intact, &error) && intact->StrandCount() == 5 && intact->groupIds.size() == 5,
			"an Alembic archive of 5 strands is read " + error))
		return;
	// Changed bytes inside an archive are left out. Alembic 1.8.12 calls Ogawa::IData::getSize on a null block when a group names a
	// missing one, and nothing short of parsing the archive a second time would tell before (2026-12-26).
	context.Note("damage inside an Alembic archive is not tried: the Alembic library itself crashes on some of it");
	const Bytes valid = ReadFile(path);
	Bytes otherMagic = valid;
	otherMagic[0] ^= 0xFF;
	const std::pair<const char*, Bytes> files[] = { { "an empty file", {} }, { "the archive without its magic", otherMagic },
		{ "text", Bytes(valid.size(), std::uint8_t('a')) } };
	for (const auto& [name, bytes] : files) {
		context.Add(std::string("Alembic, ") + name, bytes.size(), [path, bytes]() -> std::string {
			return CheckLoad(path, bytes, true, false, [](const fs::path& from, hair::GroomSource& groom, std::string* message) {
				return hair::LoadAlembicGroom(from, {}, groom, message);
			});
		});
	}
}
}

int main()
{
	return Main("pfiles_grooms", {
		{ "hair-file", PrepareHair },
		{ "groom-file", PrepareGroom },
		{ "alembic", PrepareAlembic },
	});
}
