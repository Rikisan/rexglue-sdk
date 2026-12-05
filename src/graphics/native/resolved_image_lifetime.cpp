// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
// Resource retirement extracted from the native Resolver (derived from
// ArmyOfTwoRecompilation, Copyright 2026 OpenPortroid, MIT; see
// LICENSE.ArmyOfTwoRecompilation in this directory).
#include <rex/graphics/native/resolved_image_lifetime.h>
#include <rex/graphics/native/resolve.h>
#include <rex/graphics/native/submission.h>

namespace rex::graphics::native {
std::shared_ptr<ResolvedTexture> MakeResolvedImage(Submitter& submitter) {
  return {new ResolvedTexture(), [&submitter](ResolvedTexture* texture) {
            if (!texture->image && !texture->memory && !texture->view && !texture->array_view &&
                !texture->framebuffer && texture->swizzled_views.empty()) {
              delete texture;
              return;
            }
            const auto* device = submitter.vulkan_device();
            submitter.DestroyAfter([device, texture] {
              const auto& fn = device->functions();
              const VkDevice vk_device = device->device();
              for (const auto& [swizzle, view] : texture->swizzled_views)
                fn.vkDestroyImageView(vk_device, view, nullptr);
              if (texture->framebuffer)
                fn.vkDestroyFramebuffer(vk_device, texture->framebuffer, nullptr);
              if (texture->array_view)
                fn.vkDestroyImageView(vk_device, texture->array_view, nullptr);
              if (texture->view)
                fn.vkDestroyImageView(vk_device, texture->view, nullptr);
              if (texture->image)
                fn.vkDestroyImage(vk_device, texture->image, nullptr);
              if (texture->memory)
                fn.vkFreeMemory(vk_device, texture->memory, nullptr);
              delete texture;
            });
          }};
}
}  // namespace rex::graphics::native
