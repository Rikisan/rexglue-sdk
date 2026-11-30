// Copyright (c) 2026 ReXGlue fork contributors. BSD 3-Clause; see LICENSE.
// Exact I3/I4 differential checks and coverage for the retained I1/I2 paths.
// Keep scalar/integer references independent of the production helpers.
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <random>

#include <catch2/catch_test_macros.hpp>
#include <rex/ppc/intrinsics.h>

using namespace rex::ppc;

namespace {

using Words = std::array<uint32_t, 4>;

simde__m128i Load(const Words& words) {
  return simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(words.data()));
}

Words Store(simde__m128i v) {
  Words words;
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(words.data()), v);
  return words;
}

constexpr Words Reverse(const Words& words) {
  return {words[3], words[2], words[1], words[0]};
}

// Include both signs of zeros, denormals, smallest normals, infinities, SNaNs
// and QNaNs, plus the immediate neighbours of every packed-field bound.
constexpr std::array<uint32_t, 40> kEdges = {
    0,          1,          0x007FFFFF, 0x00800000, 0x00800001, 0x80000000, 0x80000001, 0x807FFFFF,
    0x80800000, 0x80800001, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7F800001, 0xFF800001,
    0x7FC00000, 0xFFC00000, 0x7FFFFFFF, 0xFFFFFFFF, 0x403F8000, 0x403F8001, 0x403F8002, 0x40407FFE,
    0x40407FFF, 0x40408000, 0x403FFFFF, 0x40400000, 0x40400001, 0x40400003, 0x40400004, 0x4040000F,
    0x40400010, 0x404000FF, 0x40400100, 0x403FFE00, 0x404001FF, 0x40380000, 0x4047FFFF, 0x40480000,
};

struct HostMode {
  unsigned int saved = simde_mm_getcsr();
  explicit HostMode(bool flush = true) { simde_mm_setcsr(0x1F80 | (flush ? 0x8040 : 0)); }
  ~HostMode() { simde_mm_setcsr(saved); }
};

uint32_t Word(std::mt19937& random) {
  return (random() & 3) == 0 ? kEdges[random() % kEdges.size()] : uint32_t(random());
}

Words Vector(std::mt19937& random) {
  return {Word(random), Word(random), Word(random), Word(random)};
}

template <const std::array<uint32_t, 32>& Table>
uint64_t LookupMismatches() {
  uint64_t mismatches = 0;
  // Every possible combination, including independently selected table halves.
  for (uint32_t a = 0; a < 32; ++a)
    for (uint32_t b = 0; b < 32; ++b)
      for (uint32_t c = 0; c < 32; ++c)
        for (uint32_t d = 0; d < 32; ++d) {
          const Words expected = {Table[a], Table[b], Table[c], Table[d]};
          const simde__m128i indices = Load({a, b, c, d});
          mismatches += Store(vec_table_lookup(Table, indices)) != expected;
        }
  return mismatches;
}

// Independent scalar bit classification, rather than a copy of the restored
// production FP predicate. Host FP flags are not the differential contract.
bool ReferenceNanOrMin(simde__m128 r) {
  for (uint32_t word : Store(simde_mm_castps_si128(r))) {
    const uint32_t magnitude = word & 0x7FFFFFFFu;
    if (magnitude > 0x7F800000u || magnitude == 0x00800000u)
      return true;
  }
  return false;
}

simde__m128 ReferenceMadd(simde__m128 a, simde__m128 c, simde__m128 b, bool negative) {
  const auto sign = simde_mm_castsi128_ps(simde_mm_set1_epi32(int32_t(0x80000000u)));
  auto r = negative ? simde_mm_xor_ps(vec_fms(a, c, b), sign) : vec_fma(a, c, b);
  if (ReferenceNanOrMin(r)) {
    r = vec_madd_flush_tiny(r, negative ? simde_mm_xor_ps(a, sign) : a, c, b);
    r = vec_nan3(r, a, b, c);
  }
  return r;
}

template <uint32_t Lo, uint32_t Hi, uint32_t Nan, uint32_t WLo = Lo, uint32_t WHi = Hi,
          uint32_t WNan = Nan, uint32_t ActiveMask = 0xF>
uint64_t PackMismatches(const Words& in) {
  uint64_t mismatches = 0;
  for (uint8_t initial : {uint8_t(0), uint8_t(1)}) {
    uint8_t expected_sat = initial, actual_sat = initial;
    Words expected;
    for (size_t lane = 0; lane < 4; ++lane) {
      uint8_t lane_sat = 0;
      expected[lane] = pack_d3d_field(in[lane], lane == 0 ? WLo : Lo, lane == 0 ? WHi : Hi,
                                      lane == 0 ? WNan : Nan, lane_sat);
      if (ActiveMask & (1u << lane)) {
        expected_sat |= lane_sat;
      }
    }
    const auto actual =
        Store(vec_pack_d3d_fields<Lo, Hi, Nan, WLo, WHi, WNan, ActiveMask>(Load(in), actual_sat));
    mismatches += actual != expected;
    mismatches += actual_sat != expected_sat;
  }
  return mismatches;
}

uint64_t AllPackMismatches(const Words& in) {
  return PackMismatches<0x40400000, 0x404000FF, 0x40400000>(in) +
         PackMismatches<0x403F8001, 0x40407FFF, 0x403F8000, 0x403F8001, 0x40407FFF, 0x403F8000,
                        0xC>(in) +
         PackMismatches<0x403FFE01, 0x404001FF, 0x403FFE00, 0x40400000, 0x40400003, 0x40400000>(
             in) +
         PackMismatches<0x403F8001, 0x40407FFF, 0x403F8000>(in) +
         PackMismatches<0x40380001, 0x4047FFFF, 0x40380000, 0x40400000, 0x4040000F, 0x40400000>(in);
}

template <uint32_t Terms>
uint64_t DotMismatches(const Words& a, const Words& b, bool flush) {
  const uint32_t expected = vec_dot_detail::Reference<Terms>(Reverse(a), Reverse(b), flush);
  const auto actual = Store(simde_mm_castps_si128(vec_dot_detail::Dot<Terms>(
      simde_mm_castsi128_ps(Load(a)), simde_mm_castsi128_ps(Load(b)), flush)));
  uint64_t mismatches = 0;
  for (uint32_t lane : actual) {
    mismatches += lane != expected;
  }
  return mismatches;
}

}  // namespace

TEST_CASE("Estimate table lookup matches all 32^4 lane combinations",
          "[ppc][estimate][vector_hotpaths]") {
  CHECK(LookupMismatches<kVecEstimateRsqrtTable>() == 0);
  CHECK(LookupMismatches<kVecEstimateRecipTable>() == 0);
}

TEST_CASE("NaN/MIN predicate matches independent bit classification in every lane",
          "[ppc][multiply_add][vector_hotpaths]") {
  HostMode mode;
  uint64_t mismatches = 0;
  const auto check = [&](const Words& words) {
    bool expected = false;
    for (const auto word : words) {
      const auto magnitude = word & 0x7FFFFFFFu;
      expected |= magnitude > 0x7F800000u || magnitude == 0x00800000u;
    }
    return vec_any_nan_or_min(simde_mm_castsi128_ps(Load(words))) != expected;
  };
  for (uint32_t word : kEdges) {
    for (size_t lane = 0; lane < 4; ++lane) {
      Words words = {0, 0x3F800000, 0xBF800000, 0x7F800000};
      words[lane] = word;
      mismatches += check(words);
    }
  }
  std::mt19937 random(0x8392);
  for (size_t i = 0; i < 200000; ++i) {
    mismatches += check(Vector(random));
  }
  CHECK(mismatches == 0);
}

TEST_CASE("Multiply-add rare cases match independent bit classification",
          "[ppc][multiply_add][vector_hotpaths]") {
  HostMode mode;
  uint64_t mismatches = 0;
  std::mt19937 random(0x8393);
  for (size_t i = 0; i < 100000; ++i) {
    const auto a = simde_mm_castsi128_ps(Load(Vector(random)));
    const auto b = simde_mm_castsi128_ps(Load(Vector(random)));
    const auto c = simde_mm_castsi128_ps(Load(Vector(random)));
    mismatches += Store(simde_mm_castps_si128(vec_madd(a, c, b))) !=
                  Store(simde_mm_castps_si128(ReferenceMadd(a, c, b, false)));
    mismatches += Store(simde_mm_castps_si128(vec_nmsub(a, c, b))) !=
                  Store(simde_mm_castps_si128(ReferenceMadd(a, c, b, true)));
  }
  CHECK(mismatches == 0);
}

TEST_CASE("Double normalization matches the old integer dot-product finish",
          "[ppc][dot_product][vector_hotpaths]") {
  uint64_t mismatches = 0;
  // Twice the production bound. Check both normal/subnormal boundaries,
  // overflow, cancellation, one's-complement signs and every host rounding mode.
  for (unsigned int rounding = 0; rounding < 4; ++rounding) {
    HostMode mode;
    simde_mm_setcsr(0x1F80 | 0x8040 | (rounding << 13));
    const auto check = [&](int64_t sum, int32_t lowest) {
      for (bool negative : {false, true}) {
        mismatches += vec_dot_detail::FinishFinite(sum, negative, lowest) !=
                      vec_dot_detail::Finish(sum, negative, lowest);
      }
    };
    for (uint32_t width = 0; width <= 33; ++width) {
      const uint64_t power = uint64_t(1) << width;
      for (int64_t delta : {-2, -1, 0, 1, 2}) {
        const int64_t magnitude = static_cast<int64_t>(power) + delta;
        if (magnitude < 0 || magnitude >= (int64_t(1) << 34))
          continue;
        for (int32_t exponent : {-300, -128, -127, -126, -1, 0, 126, 127, 128, 129, 300}) {
          const int32_t lowest = exponent - int32_t(width);
          check(magnitude, lowest);
          check(~magnitude, lowest);
        }
      }
    }
    std::mt19937_64 random(0x8394);
    for (size_t i = 0; i < 200000; ++i) {
      const int64_t magnitude = int64_t(random() & ((uint64_t(1) << 34) - 1));
      check((random() & 1) ? magnitude : ~magnitude, int32_t(random() % 901) - 600);
    }
    CHECK(mismatches == 0);
    // Exact int->double conversion must not add host FP exception flags.
    CHECK((simde_mm_getcsr() & 0x3F) == 0);
  }
}

TEST_CASE("Vector dot products match the independent integer reference",
          "[ppc][dot_product][vector_hotpaths]") {
  uint64_t mismatches = 0;
  for (bool flush : {false, true}) {
    HostMode mode(flush);
    std::mt19937 random(0x8395);
    for (size_t i = 0; i < 100000; ++i) {
      const Words a = Vector(random), b = Vector(random);
      mismatches += DotMismatches<3>(a, b, flush);
      mismatches += DotMismatches<4>(a, b, flush);
    }
    // Special values in unused lane zero must not change a three-term dot.
    for (const uint32_t special : kEdges) {
      mismatches += DotMismatches<3>({special, 0x3F800000, 0x40000000, 0x40400000},
                                     {0, 0x40000000, 0x40400000, 0x40800000}, flush);
    }
  }
  CHECK(mismatches == 0);
}

TEST_CASE("Vector D3D fields retain scalar clamping NaNs and sticky SAT",
          "[ppc][vector][vector_hotpaths]") {
  uint64_t mismatches = 0;
  for (bool flush : {false, true}) {
    HostMode mode(flush);
    for (uint32_t word : kEdges) {
      for (size_t lane = 0; lane < 4; ++lane) {
        Words words = {0x40400000, 0x40400000, 0x40400000, 0x40400000};
        words[lane] = word;
        mismatches += AllPackMismatches(words);
      }
    }
    // Exhaust every in-range payload of every field, with adjacent outliers.
    for (uint32_t word = 0x40380000; word <= 0x40480000; word += 4) {
      mismatches += AllPackMismatches({word, word + 1, word + 2, word + 3});
    }
    std::mt19937 random(0x8396);
    for (size_t i = 0; i < 100000; ++i) {
      mismatches += AllPackMismatches(Vector(random));
    }
  }
  CHECK(mismatches == 0);
}

// Opt-in sweeps; excluded from the normal suite. Select by the exact name or
// [vector_hotpaths_exhaustive]. Do not give these ordinary [ppc]/[estimate]
// tags: an explicit Catch tag filter includes hidden tests with that tag too.
// This executes the actual SIMD helpers, not a mathematical model.
TEST_CASE("Exhaustive vector estimate follow-ups over all 2^32 inputs",
          "[.][vector_hotpaths_exhaustive][estimate_sweep]") {
  HostMode mode;
  const bool saved = vec_estimate_host.exchange(false);
  struct Restore {
    bool value;
    ~Restore() { vec_estimate_host.store(value); }
  } restore{saved};
  uint64_t rsqrt_mismatches = 0, recip_mismatches = 0;
  for (uint64_t base = 0; base < (uint64_t(1) << 32); base += 4) {
    const Words words = {uint32_t(base), uint32_t(base + 1), uint32_t(base + 2),
                         uint32_t(base + 3)};
    const auto input = simde_mm_castsi128_ps(Load(words));
    const auto rsqrt = Store(simde_mm_castps_si128(vec_estimate<estimate_reciprocal_sqrt>(input)));
    const auto recip = Store(simde_mm_castps_si128(vec_estimate<estimate_reciprocal>(input)));
    for (size_t lane = 0; lane < 4; ++lane) {
      rsqrt_mismatches += rsqrt[lane] != estimate_reciprocal_sqrt(words[lane]);
      recip_mismatches += recip[lane] != estimate_reciprocal(words[lane]);
    }
  }
  CHECK(rsqrt_mismatches == 0);
  CHECK(recip_mismatches == 0);
}

TEST_CASE("Exhaustive NaN MIN and D3D fields over all 2^32 inputs",
          "[.][vector_hotpaths_exhaustive][field_sweep]") {
  HostMode mode;
  uint64_t mismatches = 0;
  for (uint64_t base = 0; base < (uint64_t(1) << 32); base += 4) {
    const Words words = {uint32_t(base), uint32_t(base + 1), uint32_t(base + 2),
                         uint32_t(base + 3)};
    // Broadcast as well as mix: a NaN lane must not hide a missed MIN lane.
    for (uint32_t word : words) {
      const uint32_t magnitude = word & 0x7FFFFFFFu;
      mismatches += vec_any_nan_or_min(simde_mm_castsi128_ps(Load({word, word, word, word}))) !=
                    (magnitude > 0x7F800000u || magnitude == 0x00800000u);
    }
    mismatches += AllPackMismatches(words);
  }
  CHECK(mismatches == 0);
}
