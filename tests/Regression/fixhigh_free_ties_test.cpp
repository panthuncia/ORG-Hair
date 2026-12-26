// Review round 2, area fixhigh (links HairCore only): a groom with two free ties builds whatever their guide counts are.
//
// Expected value: GroomBuilder.h ("Of a free tie's strands only the flagged ones are guides ...: the solver takes no more in one
// tie") allows up to HAIR_MAX_FREE_TIE_MEMBERS (32) guides a tie, so 20 each is within the limit; and the solver
// (hairSimulate.hlsl, HairProjectFreeTies) needs each tie's guides in one block of 32 ranks, which ValidateBuiltGroom checks.
//
// Exit codes: 0 correct, 1 the bug is there, 2 the control or the setup is broken.

#include "ORGHair/GroomBuilder.h"
#include "ORGHair/GroomSource.h"
#include "ORGHair/ProceduralGroom.h"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>

namespace {

using namespace org::hair;

// A ponytail through two free rings at the same place: `guidesPerTie` flagged strands and 80 others in each, and 400 loose
// strands or so in neither, which can be guides of any rank.
GroomSource TwoFreeTies(std::uint32_t guidesPerTie)
{
    ProceduralGroomSettings s; // tests/HairTieTests.cpp's ponytail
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
    s.guideCount = 2u * guidesPerTie; // the generator flags its first strands
    s.tieGrip = 0.02f;
    s.tieAttach = GroomTieAttach::Free;
    GroomSource source = GeneratePonytail(s);
    const GroomTie tie = source.ties.at(0);
    source.ties.push_back(tie);
    const std::uint32_t tied = s.guideCount + 160u;
    for (std::uint32_t strand = 0; strand < source.strandTies.size(); ++strand) {
        source.strandTies[strand] = strand < tied ? static_cast<std::int32_t>(strand % 2u) : -1;
    }
    return source;
}

// Empty when the groom builds and is valid.
std::string Problem(std::uint32_t guidesPerTie)
{
    GroomBuildSettings settings;
    settings.maxVertexLevel = 6u;
    BuiltGroom groom;
    std::string error;
    if (!BuildGroom(TwoFreeTies(guidesPerTie), nullptr, settings, groom, &error)) return error.empty() ? "refused without a reason" : error;
    if (groom.GuideCount() < 2u * guidesPerTie) return "only " + std::to_string(groom.GuideCount()) + " guides";
    return ValidateBuiltGroom(groom);
}

int Run()
{
    if (const std::string problem = Problem(32u); !problem.empty()) {
        std::printf("CONTROL broken: two free ties of 32 guides: %s\n", problem.c_str());
        return 2;
    }
    std::puts("CONTROL ok");
    if (const std::string problem = Problem(20u); !problem.empty()) {
        std::printf("BUG two free ties: expected a valid groom with 20 guides in each, got \"%s\"\n", problem.c_str());
        return 1;
    }
    std::puts("PASS two free ties");
    return 0;
}

} // namespace

int main()
{
    int result = 2;
    try {
        result = Run();
    } catch (const std::exception& e) {
        std::printf("setup threw: %s\n", e.what());
    }
    std::fflush(stdout);
    return result;
}
