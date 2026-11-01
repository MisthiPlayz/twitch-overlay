#pragma once

#include <obs-module.h>

#include <cstdint>

class Backdrop {
public:
    Backdrop() = default;
    Backdrop(const Backdrop&) = delete;
    Backdrop& operator=(const Backdrop&) = delete;

    void release();
    void idle();
    bool blur(float radius);
    bool drawBlurred(uint32_t w, uint32_t h, float opacity);
    bool drawImage(gs_texture_t* tex, uint32_t w, uint32_t h, float opacity);

private:
    bool ensure();
    bool ensureTargets(gs_color_format fmt);
    bool pass(gs_texrender_t* dst, gs_texture_t* src, const char* tech, uint32_t w, uint32_t h, float texelX,
              float texelY, float dirX, float dirY, float radius, float sigma);

    gs_effect_t* fx_ = nullptr;
    bool failed_ = false;
    gs_texrender_t* a_ = nullptr;
    gs_texrender_t* b_ = nullptr;
    gs_color_format fmt_ = GS_RGBA;
    gs_texture_t* blurred_ = nullptr;
    gs_color_space space_ = GS_CS_SRGB;
    float vx_ = 0.0f;
    float vy_ = 0.0f;
    float vw_ = 1.0f;
    float vh_ = 1.0f;
    float tw_ = 1.0f;
    float th_ = 1.0f;
};
