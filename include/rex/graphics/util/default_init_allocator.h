#pragma once
/**
 * @file        rex/graphics/util/default_init_allocator.h
 * @brief       Allocator whose resize leaves new elements uninitialised, for
 *              the deferred command streams of the Vulkan and Direct3D 12
 *              command processors
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *              Idea from FH1-ReImagined/ReGPU src/gpu/recorded_list.h
 *              (NoInitAllocator).
 */

#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace rex::graphics {

// Default-initialises (leaves uninitialised) what resize appends. A command
// stream's WriteCommand grows the stream and then writes the command's header
// and every argument replay reads, so the value-initialisation of
// std::vector::resize was a memset per recorded command (ReGPU measured the
// same in its D3D12 recorder: ~3% of its command processor). Only for streams
// whose every writer fills what is read back.
template <typename T>
struct DefaultInitAllocator : std::allocator<T> {
  template <typename U>
  struct rebind {
    using other = DefaultInitAllocator<U>;
  };
  DefaultInitAllocator() = default;
  template <typename U>
  DefaultInitAllocator(const DefaultInitAllocator<U>&) noexcept {}
  template <typename U>
  void construct(U* p) noexcept(std::is_nothrow_default_constructible_v<U>) {
    ::new (static_cast<void*>(p)) U;
  }
  template <typename U, typename... Args>
  void construct(U* p, Args&&... args) {
    ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
  }
};

}  // namespace rex::graphics
