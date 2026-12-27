// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/texture_array.hpp"
#include "gamut/render/gpu_context.hpp"
#include "gamut/render/image.hpp"
#include <algorithm>
#include <cmath>
#include <format>
#include <string>

namespace gamut::render {
namespace {
struct LayerUniforms {
    float params[4];
};

Result<rhi::PipelineHandle> layer_pipeline(GpuContext& ctx, rhi::Format format) {
    auto vs = ctx.shader("fullscreen.vert");
    if (!vs) return std::move(vs).error();
    auto fs = ctx.shader("texture_layer.frag");
    if (!fs) return std::move(fs).error();
    rhi::PipelineDesc d;
    d.name = "texture_layer";
    d.vertex = vs.value();
    d.fragment = fs.value();
    d.cull = rhi::CullMode::None;
    d.color_targets = {{format, rhi::BlendMode::Opaque}};
    return ctx.device().create_pipeline(d);
}

// Draws each source into its layer of `array` (mip 0), then regenerates the mip chain.
Status draw_layers(GpuContext& ctx, rhi::TextureHandle array, std::uint32_t first, std::span<const TextureArrayLayer> layers) {
    rhi::Device& dev = ctx.device();
    const rhi::TextureDesc* ad = dev.describe(array);
    if (!ad || ad->type != rhi::TextureType::Tex2DArray) return make_error(ErrorCode::InvalidArgument, "not a texture array");
    if (first + layers.size() > ad->depth_or_layers) return make_error(ErrorCode::InvalidArgument, "texture array layer out of range");
    auto pl = layer_pipeline(ctx, ad->format);
    if (!pl) return std::move(pl).error();
    auto cmd = dev.begin_commands();
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const TextureArrayLayer& src = layers[i];
        const rhi::TextureDesc* sd = src.texture ? dev.describe(src.texture) : nullptr;
        const bool draw = sd && sd->type == rhi::TextureType::Tex2D && (sd->usage & rhi::TextureUsageSampled);
        rhi::RenderPassDesc rp;
        rhi::ColorAttachment ca;
        ca.texture = array;
        ca.layer = first + static_cast<std::uint32_t>(i);
        ca.load = draw ? rhi::LoadOp::DontCare : rhi::LoadOp::Clear;
        ca.clear = src.fill;
        rp.colors.push_back(ca);
        auto pass = cmd.begin_render_pass(rp);
        if (draw) {
            // The mip whose larger side is nearest the target: bilinear from there filters well
            // enough for a 2:1 step, and mip generation handles the rest of the chain.
            const float ratio = static_cast<float>(std::max(sd->width, sd->height)) / static_cast<float>(ad->width);
            const float lod = std::clamp(std::round(std::log2(std::max(ratio, 1.0f))), 0.0f,
                                         static_cast<float>(std::max(sd->mip_levels, 1u) - 1));
            pass.bind_pipeline(pl.value());
            cmd.push_uniforms(rhi::ShaderStage::Fragment, 0, LayerUniforms{{lod, 0, 0, 0}});
            pass.bind_texture(rhi::ShaderStage::Fragment, 0, src.texture, ctx.linear_clamp());
            pass.draw(3);
        }
        pass.end();
    }
    cmd.generate_mipmaps(array);
    cmd.submit();
    dev.destroy(pl.value()); // released once the submitted work no longer uses it
    return {};
}
} // namespace

Result<rhi::TextureHandle> build_texture_array(GpuContext& ctx, std::span<const TextureArrayLayer> layers, std::uint32_t size,
                                               bool srgb, std::string_view name) {
    if (ctx.device().capabilities().backend == rhi::Backend::GLES)
        return make_error(ErrorCode::Unsupported, "texture arrays need the Vulkan, Metal or D3D12 renderer");
    if (layers.empty() || layers.size() > 256) return make_error(ErrorCode::InvalidArgument, "texture array needs 1..256 layers");
    if (size == 0 || size > 8192) return make_error(ErrorCode::InvalidArgument, "texture array size must be 1..8192");
    rhi::TextureDesc d;
    d.name = std::string(name);
    d.type = rhi::TextureType::Tex2DArray;
    d.format = srgb ? rhi::Format::RGBA8_SRGB : rhi::Format::RGBA8_UNORM;
    d.width = d.height = size;
    d.depth_or_layers = static_cast<std::uint32_t>(layers.size());
    d.mip_levels = mip_count(size, size);
    d.usage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
    auto t = ctx.device().create_texture(d);
    if (!t) return t;
    if (auto s = draw_layers(ctx, t.value(), 0, layers); !s) {
        ctx.device().destroy(t.value());
        return std::move(s).error();
    }
    return t;
}

Status update_texture_array_layer(GpuContext& ctx, rhi::TextureHandle array, std::uint32_t layer, const TextureArrayLayer& source) {
    return draw_layers(ctx, array, layer, std::span(&source, 1));
}
} // namespace gamut::render
