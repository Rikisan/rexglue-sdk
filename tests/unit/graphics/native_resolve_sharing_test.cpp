// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/native/resolve_image_sharing.h>
#include <rex/graphics/native/resolve_image_pool.h>

using namespace rex::graphics::native;

static ResolveSharingInput Compatible() {
  ResolveSharingInput input;
  input.exact_copy = input.plain_format = input.single_layer_2d = true;
  input.scale4 = 4;
  input.image_width = input.texture_width = 1152;
  input.image_height = input.texture_height = 704;
  input.image_format = input.unsigned_format = input.signed_format = 100;
  return input;
}
TEST_CASE("Resolve sharing requires exact complete compatible views", "[native_resolve_sharing]") {
  CHECK(CheckResolveImageSharing(Compatible()) == ResolveSharingGuard::kCount);
  auto input = Compatible();
  input.exact_copy = false;  // MSAA/conversion/offset/partial write.
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kSource);
  input = Compatible();
  input.scale4 = 8;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kSource);
  input = Compatible();
  input.texture_width = 1120;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kShape);
  input = Compatible();
  input.image_height = 768;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kShape);
  input = Compatible();
  input.has_mips = true;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kShape);
  input = Compatible();
  input.single_layer_2d = false;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kShape);
  input = Compatible();
  input.replacement = true;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kShape);
  input = Compatible();
  input.plain_format = false;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kFormat);
  input = Compatible();
  input.unsigned_format = 37;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kFormat);
  input = Compatible();
  input.signed_format = 38;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kSigned);
  input = Compatible();
  input.signed_separate = true;
  CHECK(CheckResolveImageSharing(input) == ResolveSharingGuard::kSigned);
}

TEST_CASE("Resolve snapshots cannot be reused until cache and views release leases",
          "[native_resolve_sharing]") {
  struct Image {
    uint32_t value = 7;
  };
  ResolveImagePool<Image> pool;
  auto image = std::make_shared<Image>();
  auto cache = image;
  auto retired_views = image;
  auto* identity = image.get();
  pool.Keep(std::move(image));
  CHECK_FALSE(pool.Take(true, [](const Image&) { return true; }));
  cache.reset();
  CHECK_FALSE(pool.Take(true, [](const Image&) { return true; }));
  CHECK(retired_views->value == 7);
  retired_views.reset();  // Completed submission released its old views.
  CHECK_FALSE(pool.Take(false, [](const Image&) { return true; }));
  CHECK_FALSE(pool.Take(true, [](const Image&) { return false; }));
  auto reused = pool.Take(true, [](const Image&) { return true; });
  REQUIRE(reused);
  CHECK(reused.get() == identity);
  CHECK(pool.size() == 0);
}

TEST_CASE("Resolve spare pool is bounded and keeps externally leased images alive",
          "[native_resolve_sharing]") {
  struct Image {};
  ResolveImagePool<Image> pool;
  for (size_t i = 0; i < pool.kCapacity + 2; ++i)
    pool.Keep(std::make_shared<Image>());
  CHECK(pool.size() == pool.kCapacity);
  auto image = pool.Take(true, [](const Image&) { return true; });
  std::weak_ptr<Image> weak = image;
  pool.Clear();
  CHECK_FALSE(weak.expired());
  image.reset();
  CHECK(weak.expired());
}

TEST_CASE("Resolve pool displaces idle old formats as workloads change",
          "[native_resolve_sharing]") {
  struct Image {
    uint32_t format = 37;
  };
  ResolveImagePool<Image> pool;
  for (size_t i = 0; i < pool.kCapacity; ++i)
    pool.Keep(std::make_shared<Image>());
  auto next = std::make_shared<Image>();
  next->format = 100;
  pool.Keep(std::move(next));
  CHECK(pool.size() == pool.kCapacity);
  CHECK(pool.Take(true, [](const Image& image) { return image.format == 100; }));
  ResolveImagePool<Image> leased_pool;
  std::vector<std::shared_ptr<Image>> leases;
  for (size_t i = 0; i < leased_pool.kCapacity; ++i) {
    leases.push_back(std::make_shared<Image>());
    leased_pool.Keep(leases.back());
  }
  leased_pool.Keep(std::make_shared<Image>());
  CHECK(leased_pool.size() == leased_pool.kCapacity);
  CHECK_FALSE(leased_pool.Take(true, [](const Image&) { return true; }));
}
