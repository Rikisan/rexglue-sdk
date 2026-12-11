/**
 * @file        graphics/shader_load_memo_test.cpp
 * @brief       The shader last loaded from each guest address (ShaderLoadMemo)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

#include <rex/graphics/pipeline/shader/load_memo.h>

using rex::graphics::ShaderLoadMemo;
using rex::graphics::xenos::ShaderType;

namespace {

struct FakeShader {
  std::vector<uint32_t> words;
};

// Loads count the calls; each load makes a new shader from the words given,
// which must be the memo's copy, not the caller's memory.
struct Loader {
  std::vector<FakeShader*> made;
  const uint32_t* caller_words = nullptr;
  bool loaded_from_copy = true;
  ~Loader() {
    for (FakeShader* shader : made) {
      delete shader;
    }
  }
  FakeShader* Load(const uint32_t* words, uint32_t count) {
    if (count && words == caller_words) {
      loaded_from_copy = false;
    }
    made.push_back(new FakeShader{std::vector<uint32_t>(words, words + count)});
    return made.back();
  }
};

}  // namespace

TEST_CASE("Shader load memo reuses the last load from an address", "[graphics][shader]") {
  ShaderLoadMemo<FakeShader> memo;
  Loader loader;
  std::vector<uint32_t> memory = {1, 2, 3, 4};
  loader.caller_words = memory.data();
  auto load = [&](ShaderType type, uint32_t count) {
    return memo.FindOrLoad(type, memory.data(), count,
                           [&](const uint32_t* words) { return loader.Load(words, count); });
  };

  FakeShader* first = load(ShaderType::kVertex, 4);
  REQUIRE(loader.made.size() == 1);
  CHECK(loader.loaded_from_copy);
  CHECK(first->words == memory);

  SECTION("Same address, type and words: no new load") {
    CHECK(load(ShaderType::kVertex, 4) == first);
    CHECK(loader.made.size() == 1);
  }
  SECTION("A changed word loads again, from the new words") {
    memory[2] = 30;
    FakeShader* changed = load(ShaderType::kVertex, 4);
    CHECK(loader.made.size() == 2);
    CHECK(changed->words == memory);
    CHECK(load(ShaderType::kVertex, 4) == changed);
    CHECK(loader.made.size() == 2);
  }
  SECTION("Another type or length at the same address loads again") {
    load(ShaderType::kPixel, 4);
    CHECK(loader.made.size() == 2);
    load(ShaderType::kPixel, 3);
    CHECK(loader.made.size() == 3);
  }
  SECTION("Clear forgets every slot") {
    memo.Clear();
    load(ShaderType::kVertex, 4);
    CHECK(loader.made.size() == 2);
  }
}
