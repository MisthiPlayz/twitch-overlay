#include "backdrop.hpp"

#include <algorithm>

namespace {

const char* kEffect = R"(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float2 texel;
uniform float2 dir;
uniform float radius;
uniform float sigma;
uniform float4 vp;
uniform float2 tsize;
uniform float opacity;

sampler_state samp {
    Filter = Linear;
    AddressU = Clamp;
    AddressV = Clamp;
};

struct VIn {
    float4 pos : POSITION;
    float2 uv : TEXCOORD0;
};

struct VOut {
    float4 pos : POSITION;
    float2 uv : TEXCOORD0;
    float2 ndc : TEXCOORD1;
};

VOut VS(VIn v_in)
{
    VOut v_out;
    float4 clip = mul(float4(v_in.pos.xyz, 1.0), ViewProj);
    v_out.pos = clip;
    v_out.uv = v_in.uv;
    v_out.ndc = clip.xy / clip.w;
    return v_out;
}

float4 PSDown(VOut v_in) : TARGET
{
    float4 c = image.Sample(samp, v_in.uv + float2(-texel.x, -texel.y));
    c += image.Sample(samp, v_in.uv + float2(texel.x, -texel.y));
    c += image.Sample(samp, v_in.uv + float2(-texel.x, texel.y));
    c += image.Sample(samp, v_in.uv + float2(texel.x, texel.y));
    return c * 0.25;
}

float4 PSBlur(VOut v_in) : TARGET
{
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (float i = -8.0; i <= 8.0; i += 1.0) {
        float w = (abs(i) <= radius) ? exp(-(i * i) / (2.0 * sigma * sigma)) : 0.0;
        sum += image.Sample(samp, v_in.uv + dir * texel * i) * w;
        total += w;
    }
    return sum / total;
}

float4 PSGlass(VOut v_in) : TARGET
{
    float py = obs_glsl_compile ? (v_in.ndc.y * 0.5 + 0.5) : (0.5 - v_in.ndc.y * 0.5);
    float2 p = float2(v_in.ndc.x * 0.5 + 0.5, py);
    float2 uv = (vp.xy + p * vp.zw) / tsize;
    return image.Sample(samp, uv) * opacity;
}

float4 PSImage(VOut v_in) : TARGET
{
    float4 c = image.Sample(samp, v_in.uv);
    c.a *= opacity;
    return c;
}

technique Down
{
    pass
    {
        vertex_shader = VS(v_in);
        pixel_shader = PSDown(v_in);
    }
}

technique Blur
{
    pass
    {
        vertex_shader = VS(v_in);
        pixel_shader = PSBlur(v_in);
    }
}

technique Glass
{
    pass
    {
        vertex_shader = VS(v_in);
        pixel_shader = PSGlass(v_in);
    }
}

technique Image
{
    pass
    {
        vertex_shader = VS(v_in);
        pixel_shader = PSImage(v_in);
    }
}
)";

void setTex(gs_eparam_t* p, gs_texture_t* t, bool srgb)
{
    if (srgb)
        gs_effect_set_texture_srgb(p, t);
    else
        gs_effect_set_texture(p, t);
}

}

void Backdrop::idle()
{
    if (a_) {
        gs_texrender_destroy(a_);
        a_ = nullptr;
    }
    if (b_) {
        gs_texrender_destroy(b_);
        b_ = nullptr;
    }
    blurred_ = nullptr;
}

void Backdrop::release()
{
    idle();
    if (fx_) {
        gs_effect_destroy(fx_);
        fx_ = nullptr;
    }
}

bool Backdrop::ensure()
{
    if (fx_)
        return true;
    if (failed_)
        return false;
    char* err = nullptr;
    fx_ = gs_effect_create(kEffect, "twitch-chat-overlay-backdrop", &err);
    if (!fx_) {
        failed_ = true;
        blog(LOG_WARNING, "[twitch-chat-overlay] backdrop effect failed: %s", err ? err : "unknown error");
    }
    bfree(err);
    return fx_ != nullptr;
}

bool Backdrop::ensureTargets(gs_color_format fmt)
{
    if ((a_ || b_) && fmt_ != fmt)
        idle();
    fmt_ = fmt;
    if (!a_)
        a_ = gs_texrender_create(fmt, GS_ZS_NONE);
    if (!b_)
        b_ = gs_texrender_create(fmt, GS_ZS_NONE);
    return a_ && b_;
}

bool Backdrop::pass(gs_texrender_t* dst, gs_texture_t* src, const char* tech, uint32_t w, uint32_t h, float texelX,
                    float texelY, float dirX, float dirY, float radius, float sigma)
{
    if (!src)
        return false;
    gs_texrender_reset(dst);
    if (!gs_texrender_begin_with_color_space(dst, w, h, space_))
        return false;

    struct vec4 clear;
    vec4_zero(&clear);
    gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
    gs_ortho(0.0f, static_cast<float>(w), 0.0f, static_cast<float>(h), -100.0f, 100.0f);

    const bool srgb = space_ == GS_CS_SRGB;
    const bool previous = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(srgb);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

    struct vec2 v2;
    setTex(gs_effect_get_param_by_name(fx_, "image"), src, srgb);
    vec2_set(&v2, texelX, texelY);
    gs_effect_set_vec2(gs_effect_get_param_by_name(fx_, "texel"), &v2);
    vec2_set(&v2, dirX, dirY);
    gs_effect_set_vec2(gs_effect_get_param_by_name(fx_, "dir"), &v2);
    gs_effect_set_float(gs_effect_get_param_by_name(fx_, "radius"), radius);
    gs_effect_set_float(gs_effect_get_param_by_name(fx_, "sigma"), sigma);
    while (gs_effect_loop(fx_, tech))
        gs_draw_sprite(src, 0, w, h);

    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(previous);
    gs_texrender_end(dst);
    return true;
}

bool Backdrop::blur(float radius)
{
    blurred_ = nullptr;
    if (!ensure())
        return false;
    gs_texture_t* target = gs_get_render_target();
    if (!target)
        return false;
    const uint32_t tw = gs_texture_get_width(target);
    const uint32_t th = gs_texture_get_height(target);
    if (!tw || !th)
        return false;

    space_ = gs_get_color_space();
    if (!ensureTargets(space_ == GS_CS_SRGB ? GS_RGBA : GS_RGBA16F))
        return false;

    struct gs_rect vp;
    gs_get_viewport(&vp);
    vx_ = static_cast<float>(vp.x);
    vy_ = static_cast<float>(vp.y);
    vw_ = static_cast<float>(std::max(vp.cx, 1));
    vh_ = static_cast<float>(std::max(vp.cy, 1));
    tw_ = static_cast<float>(tw);
    th_ = static_cast<float>(th);

    int div = 1;
    while (div < 8 && radius / static_cast<float>(div) > 8.0f)
        div *= 2;
    const uint32_t sw = std::max(1u, tw / static_cast<uint32_t>(div));
    const uint32_t sh = std::max(1u, th / static_cast<uint32_t>(div));
    const float r = std::clamp(radius / static_cast<float>(div), 0.5f, 8.0f);
    const float sigma = std::max(0.5f, r * 0.5f);
    const float fd = static_cast<float>(div) * 0.25f;

    if (!pass(a_, target, "Down", sw, sh, fd / tw_, fd / th_, 0.0f, 0.0f, 0.0f, 0.0f))
        return false;
    if (!pass(b_, gs_texrender_get_texture(a_), "Blur", sw, sh, 1.0f / static_cast<float>(sw),
              1.0f / static_cast<float>(sh), 1.0f, 0.0f, r, sigma))
        return false;
    if (!pass(a_, gs_texrender_get_texture(b_), "Blur", sw, sh, 1.0f / static_cast<float>(sw),
              1.0f / static_cast<float>(sh), 0.0f, 1.0f, r, sigma))
        return false;
    blurred_ = gs_texrender_get_texture(a_);
    return blurred_ != nullptr;
}

bool Backdrop::drawBlurred(uint32_t w, uint32_t h, float opacity)
{
    if (!fx_ || !blurred_)
        return false;
    struct vec4 vp;
    struct vec2 ts;
    vec4_set(&vp, vx_, vy_, vw_, vh_);
    vec2_set(&ts, tw_, th_);
    setTex(gs_effect_get_param_by_name(fx_, "image"), blurred_, space_ == GS_CS_SRGB);
    gs_effect_set_vec4(gs_effect_get_param_by_name(fx_, "vp"), &vp);
    gs_effect_set_vec2(gs_effect_get_param_by_name(fx_, "tsize"), &ts);
    gs_effect_set_float(gs_effect_get_param_by_name(fx_, "opacity"), opacity);
    while (gs_effect_loop(fx_, "Glass"))
        gs_draw_sprite(blurred_, 0, w, h);
    return true;
}

bool Backdrop::drawImage(gs_texture_t* tex, uint32_t w, uint32_t h, float opacity)
{
    if (!tex || !ensure())
        return false;
    setTex(gs_effect_get_param_by_name(fx_, "image"), tex, true);
    gs_effect_set_float(gs_effect_get_param_by_name(fx_, "opacity"), opacity);
    while (gs_effect_loop(fx_, "Image"))
        gs_draw_sprite(tex, 0, w, h);
    return true;
}
