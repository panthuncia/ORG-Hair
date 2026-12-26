// Review 2026-12-26, area hair: CPU findings of the groom import and the builder (link HairCore only).
//
//   hair_import_build_test <hair-F3 | hair-F4 | hair-F5 | hair-F6 | hair-F7>
//
// Exit codes: 0 the finding is fixed, 1 the bug is there, 2 the control or the setup is broken, 77 skipped.

#include "ORGHair/GroomBuilder.h"
#include "ORGHair/GroomSource.h"
#include "ORGHair/HairFileReader.h"
#include "ORGHair/HairRod.h"
#include "ORGHair/HairRodCpu.h"
#include "ORGHair/ProceduralGroom.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace org::hair;

constexpr int kPass = 0;
constexpr int kBug = 1;
constexpr int kBroken = 2;
constexpr int kSkip = 77;

int Broken(const std::string& what)
{
    std::printf("CONTROL broken: %s\n", what.c_str());
    return kBroken;
}

// Straight strands along +y, a centimetre apart, `points` points each a centimetre apart. With `duplicateTip` the last
// point repeats the one before it, as exporters write a strand cut at its last vertex.
GroomSource StraightStrands(std::uint32_t strands, std::uint32_t points, bool duplicateTip)
{
    GroomSource source;
    source.strandPointOffsets.push_back(0u);
    for (std::uint32_t s = 0; s < strands; ++s) {
        for (std::uint32_t p = 0; p < points; ++p) {
            const std::uint32_t at = duplicateTip && p + 1u == points ? p - 1u : p;
            source.positions.push_back(Float3{ 0.01f * static_cast<float>(s), 0.01f * static_cast<float>(at), 0.0f });
            source.widths.push_back(8.0e-5f);
        }
        source.strandPointOffsets.push_back(static_cast<std::uint32_t>(source.positions.size()));
    }
    return source;
}

// ---- hair-F3: a guide with two coincident points never solves its twist ----

// Builds the groom, takes its first guide as the solver gets it, turns the guide's fourth frame by 0.5 rad about its segment
// and runs the frames' solve once. Returns the largest turn it took, below 0 when the groom does not build.
float TurnTaken(bool duplicateTip)
{
    using namespace org::hair::rodcpu;
    const GroomSource source = StraightStrands(4u, 9u, duplicateTip);
    BuiltGroom groom;
    std::string error;
    if (!BuildGroom(source, nullptr, GroomBuildSettings{}, groom, &error) || groom.GuideCount() == 0u) {
        std::printf("the groom did not build: %s\n", error.c_str());
        return -1.0f;
    }
    Strand strand;
    strand.rest = GuideRestPoints(groom, 0u);
    const std::size_t n = strand.rest.size();
    if (n < 6u) {
        std::printf("the guide has %zu points\n", n);
        return -1.0f;
    }
    // No prestress: a straight strand needs none here (gravity plays no part in the frames' solve).
    strand.rod.bend.assign(n, Float3{});
    strand.rod.tensions.assign(n, 0.0f);
    strand.rod.twists.assign(n, 0.0f);
    strand.normal = groom.rootBindings[groom.guideStrandIndices[0]].restNormal;
    strand.x = strand.rest;
    strand.previous = strand.rest;
    strand.rigid = strand.rest;
    strand.reaction.assign(n, 0.0f);
    strand.frames.assign(n - 1u, HairQuatIdentity());
    ResetFrames(strand);
    const Float3 direction = HairSfNormalize(strand.x[4] - strand.x[3], strand.normal);
    strand.frames[3] = HairQuatMul(HairQuatAxisAngle(direction, 0.5f), strand.frames[3]);
    RodSettings settings;
    settings.head = false;
    settings.neck = false;
    settings.shapeCompliance = 0.0f;
    settings.restForces = false;
    return UpdateFrames(strand, settings);
}

int DuplicatePoints()
{
    // Expected value: a straight rod with no rest twist, held at the root, has zero energy only where no frame is turned, so
    // the solve takes the 0.5 rad back. A point repeated at the tip carries no length and cannot change that.
    const float control = TurnTaken(false);
    if (!(control > 0.3f && control < 0.7f)) return Broken("a strand of distinct points turned " + std::to_string(control) + " rad, not about 0.5");
    std::puts("CONTROL ok");
    const float turned = TurnTaken(true);
    if (turned < 0.0f) {
        // A build that refuses such a groom with a reason is a fix too.
        std::puts("fixed: the builder refuses a strand with coincident points");
        return kPass;
    }
    if (!(turned > 0.3f && turned < 0.7f)) {
        std::printf("BUG hair-F3: expected a turn of about %.3f rad with the tip point repeated, got %.3f\n", control, turned);
        return kBug;
    }
    return kPass;
}

// ---- hair-F4: BuildGroom returns a groom with a free tie its own validation refuses ----

ProceduralGroomSettings Ponytail(GroomTieAttach attach)
{
    // tests/HairTieTests.cpp's ponytail, with 64 guides in place of 32.
    ProceduralGroomSettings s;
    s.strandCount = 600u;
    s.capRadius = 0.09f;
    s.capAngleRadians = 75.0f * 3.14159265f / 180.0f;
    s.rootWidth = 80e-6f;
    s.tipWidth = 40e-6f;
    s.obstacles.push_back({ Float3{ 0.0f, -0.081f, 0.0f }, Float3{ 0.0f, -0.288f, 0.0f }, 0.0504f });
    s.tieDirection = { 0.0f, 0.35f, 1.0f };
    s.tieDistance = 0.11f;
    s.tieRadius = 0.012f;
    s.tailDirection = { 0.0f, -0.3f, 1.0f };
    s.strandLength = 0.28f;
    s.lengthVariation = 0.15f;
    s.droop = 2.5f;
    s.pointsPerStrand = 25u;
    s.guideCount = 64u;
    s.tieGrip = 0.02f;
    s.tieAttach = attach;
    return s;
}

int FreeTieMembers()
{
    // Expected value: GroomBuilder.h's own check (ValidateBuiltGroom), which the .groom loader runs on every file.
    GroomBuildSettings settings;
    settings.maxVertexLevel = 6u;
    BuiltGroom groom;
    std::string error;
    if (!BuildGroom(GeneratePonytail(Ponytail(GroomTieAttach::Transform)), nullptr, settings, groom, &error))
        return Broken("the ponytail with an attached tie did not build: " + error);
    if (groom.GuideCount() <= 32u) return Broken("the ponytail has " + std::to_string(groom.GuideCount()) + " guides, not more than 32");
    if (const std::string problem = ValidateBuiltGroom(groom); !problem.empty()) return Broken("the ponytail with an attached tie: " + problem);
    std::puts("CONTROL ok");
    BuiltGroom freeGroom;
    error.clear();
    if (!BuildGroom(GeneratePonytail(Ponytail(GroomTieAttach::Free)), nullptr, settings, freeGroom, &error)) {
        if (error.empty()) return Broken("the free tie's build failed without a reason");
        std::printf("fixed: refused (%s)\n", error.c_str());
        return kPass;
    }
    if (const std::string problem = ValidateBuiltGroom(freeGroom); !problem.empty()) {
        std::printf("BUG hair-F4: expected BuildGroom to fail or to return a valid groom, got true and \"%s\"\n", problem.c_str());
        return kBug;
    }
    return kPass;
}

// ---- hair-F5: a .hair header with a huge strand count ----

// A .hair file: the 128-byte header and `points` points. No segments array: every strand has one segment.
bool WriteHairFile(const std::filesystem::path& path, std::uint32_t strandCount, std::uint32_t points)
{
    std::vector<char> bytes(128u + std::size_t{ points } * 12u, 0);
    const std::uint32_t flags = 2u; // a points array
    const std::uint32_t segments = 1u;
    const float thickness = 1.0f;
    std::memcpy(bytes.data(), "HAIR", 4u);
    std::memcpy(bytes.data() + 4u, &strandCount, 4u);
    std::memcpy(bytes.data() + 8u, &points, 4u);
    std::memcpy(bytes.data() + 12u, &flags, 4u);
    std::memcpy(bytes.data() + 16u, &segments, 4u);
    std::memcpy(bytes.data() + 20u, &thickness, 4u);
    for (std::uint32_t p = 0; p < points; ++p) {
        const float y = static_cast<float>(p);
        std::memcpy(bytes.data() + 128u + std::size_t{ p } * 12u + 4u, &y, 4u);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

int HugeStrandCount()
{
#if defined(_WIN32)
    // Expected value: HairFileReader.h ("Returns false and sets `error` for files that ... are malformed"). The process is held
    // to 1 GiB, so the 16 GiB the reader asks for fails here whatever the machine's page file, and nothing is committed.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return kSkip;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.ProcessMemoryLimit = std::size_t{ 1 } << 30;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) || !AssignProcessToJobObject(job, GetCurrentProcess())) {
        std::puts("SKIP: the process cannot be put in a job object");
        return kSkip;
    }
    const auto directory = std::filesystem::temp_directory_path();
    const std::string prefix = "regression_hair_f5_" + std::to_string(GetCurrentProcessId());
    const auto good = directory / (prefix + "_good.hair");
    const auto huge = directory / (prefix + "_huge.hair");
    struct Cleanup {
        std::filesystem::path a, b;
        ~Cleanup()
        {
            std::error_code ignored;
            std::filesystem::remove(a, ignored);
            std::filesystem::remove(b, ignored);
        }
    } cleanup{ good, huge };
    if (!WriteHairFile(good, 2u, 4u) || !WriteHairFile(huge, 0xFFFFFFFFu, 4u)) return Broken("the files could not be written");
    GroomSource source;
    std::string error;
    if (!LoadHairFile(good, source, &error) || source.StrandCount() != 2u) return Broken("two strands of two points did not load: " + error);
    std::puts("CONTROL ok");
    error.clear();
    try {
        if (LoadHairFile(huge, source, &error)) {
            std::puts("BUG hair-F5: expected false for 4294967295 strands in a file of 4 points, got true");
            return kBug;
        }
    } catch (const std::bad_alloc&) {
        std::puts("BUG hair-F5: expected false and an error for 4294967295 strands in a file of 4 points, got std::bad_alloc");
        return kBug;
    }
    return error.empty() ? Broken("false without an error") : kPass;
#else
    return kSkip;
#endif
}

// ---- hair-F6: a path the ANSI code page does not hold ----

int UnrepresentablePath()
{
#if defined(_WIN32)
    // Expected value: HairFileReader.h ("Returns false and sets `error` for files that cannot be opened"). The name holds a lone
    // surrogate, which no code page converts (UTF-8 as the code page included), so the test does not depend on the machine's.
    // On a Western code page a Japanese or Cyrillic file name does the same.
    GroomSource source;
    std::string error;
    try {
        if (LoadHairFile(std::filesystem::path(L"regression_hair_missing.hair"), source, &error) || error.empty())
            return Broken("a missing file with an ASCII name did not return false with an error");
    } catch (const std::exception& e) {
        return Broken(std::string("a missing file with an ASCII name threw ") + e.what());
    }
    std::puts("CONTROL ok");
    const wchar_t name[] = { L'r', L'e', L'v', L'i', L'e', L'w', L'_', static_cast<wchar_t>(0xD800), L'.', L'h', L'a', L'i', L'r', L'\0' };
    error.clear();
    try {
        if (LoadHairFile(std::filesystem::path(name), source, &error) || error.empty()) {
            std::puts("BUG hair-F6: expected false with an error for a missing file, got something else");
            return kBug;
        }
    } catch (const std::exception& e) {
        std::printf("BUG hair-F6: expected false with an error for a missing file, got an exception: %s\n", e.what());
        return kBug;
    }
    return kPass;
#else
    return kSkip;
#endif
}

// ---- hair-F7: a failed build leaves the groom partly filled ----

int FailedBuildLeavesGroom()
{
    // Strand 0 passes through a tie at `arc` metres; the strands are 0.08 m long.
    const auto tied = [](float arc) {
        GroomSource source = StraightStrands(4u, 9u, false);
        GroomTie tie;
        tie.center = Float3{ 0.0f, arc, 0.0f };
        tie.axis = Float3{ 0.0f, 1.0f, 0.0f };
        source.ties.push_back(tie);
        source.strandTies.assign(source.StrandCount(), -1);
        source.strandTieArcLengths.assign(source.StrandCount(), 0.0f);
        source.strandTies[0] = 0;
        source.strandTieArcLengths[0] = arc;
        return source;
    };
    BuiltGroom groom;
    std::string error;
    if (!BuildGroom(tied(0.04f), nullptr, GroomBuildSettings{}, groom, &error)) return Broken("a tie halfway along did not build: " + error);
    if (const std::string problem = ValidateGroomSource(tied(0.08f)); !problem.empty()) return Broken("the source is refused before the build: " + problem);
    BuiltGroom failed;
    error.clear();
    if (BuildGroom(tied(0.08f), nullptr, GroomBuildSettings{}, failed, &error)) return Broken("a tie at the tip built; the setup needs another failing rig");
    std::puts("CONTROL ok");
    // Expected value: GroomBuilder.h ("Returns false ... `groom` is left empty in that case").
    if (!failed.strands.empty() || !failed.clusters.empty() || !failed.points.empty()) {
        std::printf("BUG hair-F7: expected an empty groom after \"%s\", got %zu strands, %zu clusters, %zu points\n", error.c_str(), failed.strands.size(),
            failed.clusters.size(), failed.points.size());
        return kBug;
    }
    return kPass;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string_view finding = argc > 1 ? argv[1] : "";
    try {
        if (finding == "hair-F3") return DuplicatePoints();
        if (finding == "hair-F4") return FreeTieMembers();
        if (finding == "hair-F5") return HugeStrandCount();
        if (finding == "hair-F6") return UnrepresentablePath();
        if (finding == "hair-F7") return FailedBuildLeavesGroom();
    } catch (const std::exception& e) {
        return Broken(std::string("unexpected exception: ") + e.what());
    }
    std::puts("usage: hair_import_build_test <hair-F3 | hair-F4 | hair-F5 | hair-F6 | hair-F7>");
    return kBroken;
}
