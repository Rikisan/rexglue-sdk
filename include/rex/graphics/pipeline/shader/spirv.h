#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <atomic>
#include <bit>
#include <vector>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/xenos.h>

namespace rex::graphics {

class SpirvShader : public Shader {
 public:
  // Exact values for the common cases of texture_integer_scale_bits. A slot
  // with any other bits set still uses the per-draw system constant.
  struct TextureFormatSpecialization {
    static constexpr uint32_t kNormalized = UINT32_C(1) << 24;
    static constexpr uint32_t kPoint = UINT32_C(1) << 26;
    static constexpr uint8_t kAllSigned = uint8_t(xenos::TextureSign::kSigned) * 0x55;

    uint32_t slots = 0;
    uint32_t normalized = 0;
    uint32_t point = 0;
    // Sample instructions can use LOD 0 where the bound 2D views and all
    // samplers for this slot make their hardware LOD immaterial.
    uint32_t lod_zero = 0;
    uint32_t sign_slots = 0;
    uint32_t signed_slots = 0;
    // Guest fetch word 2, ordered by fetch index for the set bits. The same
    // word describes the size of 2D, stacked and 3D textures in different ways.
    uint32_t size_slots = 0;
    std::array<uint32_t, 8> size_words{};

    // Bits read by the translator for the layer clamp mode, result exponent,
    // LOD and volume filters, and actual dimensionality. Addresses, swizzles
    // and sampler state continue to come from the usual bindings.
    struct FetchParameters {
      uint32_t clamp = 0;
      uint32_t exponent = 0;
      uint32_t lod = 0;
      uint32_t dimension = 0;

      bool operator==(const FetchParameters&) const = default;
    };
    uint32_t fetch_parameter_slots = 0;
    std::array<FetchParameters, 16> fetch_parameters{};

    bool empty() const {
      return !(slots | lod_zero | sign_slots | size_slots | fetch_parameter_slots);
    }
    uint32_t SizeWord(uint32_t slot_mask) const {
      return size_words[std::popcount(size_slots & (slot_mask - 1))];
    }
    const FetchParameters& GetFetchParameters(uint32_t slot_mask) const {
      return fetch_parameters[std::popcount(fetch_parameter_slots & (slot_mask - 1))];
    }
    // Populate in ascending fetch index order, as with size_words.
    void AddFetchParameters(uint32_t slot, const xenos::xe_gpu_texture_fetch_t& fetch) {
      fetch_parameters[std::popcount(fetch_parameter_slots)] = {
          fetch.dword_0 & UINT32_C(0x00060000), fetch.dword_3 & UINT32_C(0x0007E000),
          fetch.dword_4 & UINT32_C(0xFFFFF3FF), fetch.dword_5 & UINT32_C(0x00000600)};
      fetch_parameter_slots |= UINT32_C(1) << slot;
    }

    void SetSigns(uint32_t slot, uint8_t signs) {
      if (signs == 0 || signs == kAllSigned) {
        const uint32_t mask = UINT32_C(1) << slot;
        sign_slots |= mask;
        signed_slots |= signs ? mask : 0;
      }
    }

    void Set(uint32_t slot, uint32_t bits) {
      if (bits & ~(kNormalized | kPoint)) {
        return;
      }
      const uint32_t mask = UINT32_C(1) << slot;
      slots |= mask;
      normalized |= (bits & kNormalized) ? mask : 0;
      point |= (bits & kPoint) ? mask : 0;
    }

    bool operator==(const TextureFormatSpecialization&) const = default;
  };

  class SpirvTranslation : public Translation {
   public:
    explicit SpirvTranslation(SpirvShader& shader, uint64_t modification)
        : Translation(shader, modification) {}
    SpirvTranslation(SpirvShader& shader, uint64_t modification,
                     TextureFormatSpecialization texture_formats)
        : Translation(shader, modification), texture_formats_(texture_formats) {}

    const TextureFormatSpecialization& texture_formats() const { return texture_formats_; }

   private:
    TextureFormatSpecialization texture_formats_;
  };

  explicit SpirvShader(xenos::ShaderType shader_type, uint64_t ucode_data_hash,
                       const uint32_t* ucode_dwords, size_t ucode_dword_count,
                       std::endian ucode_source_endian = std::endian::big);

  // Resource bindings are gathered after the successful translation of any
  // modification for simplicity of translation (and they don't depend on
  // modification bits).

  struct TextureBinding {
    uint32_t fetch_constant : 5;
    // Stacked and 3D are separate TextureBindings.
    xenos::FetchOpDimension dimension : 2;
    uint32_t is_signed : 1;
  };
  // Safe to hash and compare with memcmp for layout hashing.
  const std::vector<TextureBinding>& GetTextureBindingsAfterTranslation() const {
    return texture_bindings_;
  }
  const uint32_t GetUsedTextureMaskAfterTranslation() const { return used_texture_mask_; }
  uint32_t GetLodZeroCandidateMaskAfterTranslation() const { return lod_zero_candidate_mask_; }
  uint32_t GetTextureSizeMaskAfterTranslation() const { return texture_size_mask_; }

  struct SamplerBinding {
    uint32_t fetch_constant : 5;
    xenos::TextureFilter mag_filter : 2;
    xenos::TextureFilter min_filter : 2;
    xenos::TextureFilter mip_filter : 2;
    xenos::AnisoFilter aniso_filter : 3;
    // getBCF samples with the border color forced to forced_border_color.
    uint32_t border_color_forced : 1;
    xenos::BorderColor forced_border_color : 2;
  };
  const std::vector<SamplerBinding>& GetSamplerBindingsAfterTranslation() const {
    return sampler_bindings_;
  }

 protected:
  Translation* CreateTranslationInstance(uint64_t modification) override;

 private:
  friend class SpirvShaderTranslator;

  std::atomic_flag bindings_setup_entered_ = ATOMIC_FLAG_INIT;
  std::vector<TextureBinding> texture_bindings_;
  std::vector<SamplerBinding> sampler_bindings_;
  uint32_t used_texture_mask_ = 0;
  uint32_t lod_zero_candidate_mask_ = 0;
  uint32_t texture_size_mask_ = 0;
};

}  // namespace rex::graphics
