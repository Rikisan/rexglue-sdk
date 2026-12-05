// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once
#include <memory>

namespace rex::graphics::native {
class Submitter;
struct ResolvedTexture;
// Submitter outlives both resolver and texture cache. Last release retires
// views/image/memory after the current submission, including pending readers.
std::shared_ptr<ResolvedTexture> MakeResolvedImage(Submitter& submitter);
}  // namespace rex::graphics::native
