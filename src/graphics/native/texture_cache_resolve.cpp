// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
// Uses the native cache's view/copy bookkeeping, ported from VulkanTextureCache
// (Xenia, Copyright 2022 Ben Vanik, BSD-3-Clause).
#include <rex/graphics/native/texture_cache.h>
#include <rex/graphics/native/resolve.h>
#include <rex/graphics/native/submission.h>
#include <rex/cvar.h>
#include <algorithm>
#include <utility>
#include <vector>

REXCVAR_DEFINE_BOOL(native_share_resolve_images, false, "GPU",
                    "Experimental Native scale1 resolve: the texture cache leases a compatible "
                    "complete resolve image instead of copying it again. Keeps guest memory and "
                    "presentation snapshots; unsupported formats and views use the normal copy")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::graphics::native {
bool NativeTextureCache::IsPlainResolveColor(const HostFormat& format) {
  switch (format.load_shader) {
    case kLoadShaderIndex8bpb:
    case kLoadShaderIndex16bpb:
    case kLoadShaderIndex32bpb:
    case kLoadShaderIndex64bpb:
    case kLoadShaderIndex128bpb:
      return !format.block_compressed;
    default:
      return false;
  }
}

bool NativeTextureCache::ShareResolveImage(const ResolveDestination& destination,
                                           const std::shared_ptr<ResolvedTexture>& image) {
  if (!share_resolve_images_)
    return false;
  ++resolve_sharing_stats_.candidates;
  auto reject = [&](ResolveSharingGuard guard) {
    ++resolve_sharing_stats_.fallback;
    ++resolve_sharing_stats_.guards[uint32_t(guard)];
    return false;
  };
  if (!image || image->from_depth || !image->shareable_exact_copy || !image->placeable ||
      image->address != destination.base || image->dest_texture_base != destination.base ||
      image->dest_x_offset || image->dest_pitch_aligned != destination.pitch_texels ||
      image->dest_texture_format != destination.format ||
      uint32_t(image->dest_endian) != uint32_t(destination.endianness))
    return reject(ResolveSharingGuard::kSource);
  Texture* found = FindResolveDestinationTexture(destination);
  if (!found)
    return reject(ResolveSharingGuard::kShape);
  auto& texture = *static_cast<NativeTexture*>(found);
  const TextureKey key = texture.key();
  const auto& formats = GetHostFormatPair(key);
  ResolveSharingInput input;
  input.exact_copy = image->shareable_exact_copy;
  input.scale4 = image->scale4;
  input.single_layer_2d =
      key.dimension == xenos::DataDimension::k2DOrStacked && key.GetDepthOrArraySize() == 1;
  input.replacement = texture.is_replacement();
  input.has_mips = key.mip_max_level || texture.GetGuestMipsSize() || !texture.GetGuestBaseSize();
  input.signed_separate = key.signed_separate;
  input.image_width = image->host_width;
  input.image_height = image->host_height;
  input.texture_width = key.GetWidth();
  input.texture_height = key.GetHeight();
  input.plain_format = IsPlainResolveColor(formats.format_unsigned);
  input.image_format = uint32_t(image->vk_format);
  input.unsigned_format = uint32_t(formats.format_unsigned.format);
  input.signed_format = uint32_t(formats.format_signed.format);
  auto guard = CheckResolveImageSharing(input);
  if (guard != ResolveSharingGuard::kCount)
    return reject(guard);
  if (image->red_blue_swapped && !submitter_.vulkan_device()->properties().imageViewFormatSwizzle)
    return reject(ResolveSharingGuard::kFormat);
  // Same validity/watch operation as a successful physical copy. A racing
  // invalidation keeps the ordinary load/copy fallback responsible for data.
  if (!MarkTextureUpToDate(texture))
    return reject(ResolveSharingGuard::kMemory);
  texture.MarkAsUsed();
  texture.SetResolveImage(image);
  ++resolve_sharing_stats_.shared;
  return true;
}

NativeTextureCache::ResolveSharingStats NativeTextureCache::TakeResolveSharingStats() {
  auto result = resolve_sharing_stats_;
  resolve_sharing_stats_ = {};
  resolve_sharing_stats_.live = result.live;
  return result;
}

VkImage NativeTextureCache::NativeTexture::ResolveImageHandle() const {
  return resolve_image_->image;
}
NativeTextureCache::NativeTexture::Usage NativeTextureCache::NativeTexture::ResolveImageUsage()
    const {
  return resolve_image_->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
             ? Usage::kSampled
             : Usage::kTransferDestination;
}
void NativeTextureCache::NativeTexture::InvalidateViews() {
  auto& cache = static_cast<NativeTextureCache&>(texture_cache());
  CollectRetiredViews();
  last_view_arguments_ = UINT32_MAX;
  last_view_ = VK_NULL_HANDLE;
  if (views_.empty())
    return;
  RetiredViews retired;
  retired.submission = cache.submitter_.current();
  retired.frame = cache.view_frame_;
  retired.views = std::move(views_);
  retired.image = resolve_image_;
  retired_views_.push_back(std::move(retired));
  views_.clear();
  if (!retired_listed_) {
    retired_listed_ = true;
    cache.textures_with_retired_views_.push_back(this);
  }
}
void NativeTextureCache::NativeTexture::CollectRetiredViews(bool all) {
  auto& cache = static_cast<NativeTextureCache&>(texture_cache());
  const auto* device = cache.submitter_.vulkan_device();
  uint64_t completed = 0;
  bool completed_known = false;
  for (auto it = retired_views_.begin(); it != retired_views_.end();) {
    if (!all) {
      // Still in the frame it was retired in: the frame's descriptor sets may
      // hold the views, and Bindings finds them by handle until EndFrame.
      if (it->frame == cache.view_frame_) {
        ++it;
        continue;
      }
      // The frame ended: everything recorded in it is in submissions before
      // the current one.
      if (!it->frame_ended) {
        it->frame_ended = true;
        it->submission = cache.submitter_.current();
        ++it;
        continue;
      }
      if (!completed_known) {
        completed = cache.submitter_.completed();
        completed_known = true;
      }
      if (it->submission > completed) {
        ++it;
        continue;
      }
    }
    for (const auto& [key, view] : it->views)
      device->functions().vkDestroyImageView(device->device(), view, nullptr);
    // The image lease is released after its views. At destruction of the
    // NativeTexture, the base has already waited for all its readers.
    it = retired_views_.erase(it);
  }
  if (retired_views_.empty() && retired_listed_) {
    retired_listed_ = false;
    auto& list = cache.textures_with_retired_views_;
    list.erase(std::remove(list.begin(), list.end(), this), list.end());
  }
}

void NativeTextureCache::BeginFrame() {
  TextureCache::BeginFrame();
  ++view_frame_;
  if (textures_with_retired_views_.empty())
    return;
  // CollectRetiredViews removes a texture whose list empties: iterate a copy.
  std::vector<NativeTexture*> textures = textures_with_retired_views_;
  for (NativeTexture* texture : textures)
    texture->CollectRetiredViews();
}
void NativeTextureCache::NativeTexture::SetResolveImage(
    const std::shared_ptr<ResolvedTexture>& image) {
  auto& cache = static_cast<NativeTextureCache&>(texture_cache());
  const bool changed = resolve_image_ != image;
  if (changed) {
    InvalidateViews();
    if (resolve_image_)
      ++cache.resolve_sharing_stats_.replaced;
    else
      ++cache.resolve_sharing_stats_.live;
    resolve_image_ = image;
  }
  const bool swapped = red_blue_swapped_ != image->red_blue_swapped;
  if (swapped)
    set_red_blue_swapped(image->red_blue_swapped);
  if (changed || swapped)
    cache.RebindTexture(*this);
}
void NativeTextureCache::NativeTexture::DropResolveImage(bool rebind) {
  if (!resolve_image_)
    return;
  auto& cache = static_cast<NativeTextureCache&>(texture_cache());
  // Retire views before the lease can release their image. The cache's own
  // image/usage were never overwritten, so a normal load can resume there.
  InvalidateViews();
  resolve_image_.reset();
  --cache.resolve_sharing_stats_.live;
  ++cache.resolve_sharing_stats_.detached;
  if (rebind)
    cache.RebindTexture(*this);
}
}  // namespace rex::graphics::native
