// hyprshadow — layered ("smooth") window shadows for Hyprland.
//
// Hyprland's own drop shadow is one soft layer. A real shadow is dark and tight
// right under the window and fades into a long soft tail. Like layered CSS
// shadows (tobiasahlin.com/blog/layered-smooth-box-shadows), this draws N layers
// with Hyprland's own shadow shader; layer i has spread and offset
//     range * e(i/N), offset * e(i/N),  e(t) = t^curve   (ease-in)
// and the same low alpha, so they add up to a dark core and a soft tail.
//
// The outermost layer is exactly Hyprland's configured shadow box
// (decoration:shadow:range / offset / scale), so the extents and damage that
// Hyprland computes for the shadow still cover every layer. Colors (active /
// inactive, focus fade) also come from decoration:shadow:color / color_inactive.
//
// Hooks CHyprDropShadowDecoration::render (called by the shadow pass element).

#define WLR_USE_UNSTABLE

#include <any>
#include <sstream>
#include <string>
#include <vector>

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/WindowRenderPresentation.hpp>
#include <hyprland/src/render/decorations/AnimatedDecorationGradient.hpp>
#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/helpers/math/CornerRadii.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Shader.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>

// m_gradient (focus fade between active / inactive colors) is private. Everything this
// header depends on is included above, so the define only opens up this one class.
#define private public
#include <hyprland/src/render/decorations/CHyprDropShadowDecoration.hpp>
#undef private

#include <algorithm>
#include <cmath>

inline HANDLE PHANDLE = nullptr;

namespace {
    // ---------------------------------------------------------------- config
    // Defaults are in logical px (tuned on 24" 1080p, scale 1); scaled by the monitor scale.

    SP<Config::Values::CBoolValue>  g_cfgEnabled;
    SP<Config::Values::CFloatValue> g_cfgLayers;   // number of layers (2..10)
    SP<Config::Values::CFloatValue> g_cfgCurve;    // easing exponent: 1 = linear, 2 = quad, 3 = cubic
    SP<Config::Values::CFloatValue> g_cfgStrength; // total darkness, multiplier on the shadow color alpha
    SP<Config::Values::CFloatValue> g_cfgMinRange; // spread of the innermost layer, logical px
    SP<Config::Values::CBoolValue>  g_cfgFloatNoOverlap; // no_overlap also between two floating windows (focus no longer decides whose shadow is on top)
    SP<Config::Values::CBoolValue>  g_cfgNoOverlap; // never draw a shadow over another window
    SP<Config::Values::CFloatValue> g_cfgCornerSoft; // half-width of the windows' antialiased corner edge, logical px
    SP<Config::Values::CFloatValue> g_cfgBrightCap;  // v3.0-3.1 option, kept so old configs still parse; unused
    SP<Config::Values::CFloatValue> g_cfgBrightBoost; // how much more a bright background darkens (0..0.95), 0 = plain shadow

    // ---------------------------------------------------------------- own shader
    // The shadow is drawn by our own shader, not Hyprland's: it needs per-pixel knowledge
    // of the other windows. Cutting them out of the damage region (v2.4) could only go
    // whole pixels, and the soft antialiased corner of a neighbour came out as a stepped
    // dark rim. Here every pixel weighs the shadow by how much of it the neighbours'
    // rounded shapes leave uncovered, with the curve Hyprland cuts windows with.
    //
    // Bright backgrounds: a plain shadow darkens by a ratio, so over a bright wallpaper the
    // gap stayed brighter than the (dimmed glass) window and the shadow looked missing.
    // With bright_boost the shader reads what is behind it (a copy of that bit of the
    // framebuffer) and darkens bright pixels more, by scaling rgb by one factor, so hue and
    // texture stay (v3.0's per-channel GL_MIN cap turned bright blue into a flat grey band).
    // The darkening is a constant step s in phi(L) = ln L - beta L: two windows' shadows
    // then add their steps, the same in either drawing order, i.e. with either focus.
    constexpr int MAX_LAYERS = 10, MAX_OTHERS = 12;

    constexpr const char* SHADOW_FRAG = R"GLSL(#version 300 es
precision highp float;
in vec2 v_texcoord;
layout(location = 0) out vec4 fragColor;

uniform vec2  quadSize;     // drawn box, px; everything below is in its pixel space
uniform vec4  win;          // own window x, y, w, h
uniform float radius;       // corner radius of every window, px
uniform float rp;           // rounding power (2 = circle)
uniform float soft;         // half-width of a window's antialiased corner band (rounding.glsl SMOOTHING_CONSTANT)
uniform vec2  shadowOff;    // px
uniform int   nLayers;
uniform float layerR[10];   // spread of each layer, px
uniform float layerA;       // alpha of one layer
uniform float power;        // falloff exponent (decoration:shadow:render_power)
uniform vec4  color;        // sRGB, unpremultiplied
uniform int   nOthers;
uniform vec4  others[12];   // the other windows: x, y, w, h
uniform float fade;         // the window's alpha (in layerA)
uniform float beta;         // bright_boost; 0 = plain shadow, premultiplied over
uniform sampler2D bgTex;    // what is behind, copied from the framebuffer (beta > 0)
uniform ivec2 bgOrigin;     // framebuffer pixel of bgTex's (0, 0)

float rnorm(vec2 v) {
    return rp == 2.0 ? length(v) : pow(pow(v.x, rp) + pow(v.y, rp), 1.0 / rp);
}

float sdfBox(vec2 p, vec4 b) {
    vec2  h = b.zw * 0.5;
    float r = min(radius, min(h.x, h.y));
    vec2  q = abs(p - b.xy - h) - h + r;
    return rnorm(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

// how much of this pixel the window draws: Hyprland's rounding.glsl curve
float coverage(vec2 p, vec4 b) {
    vec2 h = b.zw * 0.5;
    vec2 a = abs(p - b.xy - h);
    if (a.x > h.x || a.y > h.y)
        return 0.0;
    float r = min(radius, min(h.x, h.y));
    vec2  q = a - h + r;
    if (r <= 0.0 || q.x + q.y <= r)
        return 1.0;
    float s = max(soft, 0.05);
    return 1.0 - smoothstep(0.0, 1.0, (rnorm(max(q, 0.0)) - r + s) / (2.0 * s));
}

// how much light the layers of a window's shadow let through at p
float layersT(vec2 p, vec4 b) {
    float d = max(sdfBox(p - shadowOff, b), 0.0);
    float T = 1.0;
    for (int i = 0; i < 10; ++i) {
        if (i >= nLayers)
            break;
        float R = layerR[i];
        if (d < R)
            T *= 1.0 - layerA * pow((R - d) / R, power);
    }
    return T;
}

void main() {
    vec2 p = v_texcoord * quadSize;

    // under the window itself only where it is whole: its (translucent) glass stays
    // clean, while its soft corner pixels still have the shadow under them, no seam
    float ownCov = coverage(p, win);
    if (ownCov >= 0.999)
        discard;

    // Nothing of ours on another window, not even on its soft corner pixels: the focused
    // window is drawn last, so a weighted share there landed on top of the neighbour's
    // edge while the neighbour's landed under the focused one's, and the corners looked
    // different with the focus. This way each window's edge has only its own shadow under
    // it, and the result does not depend on the drawing order (= on the focus).
    for (int i = 0; i < 12; ++i) {
        if (i >= nOthers)
            break;
        if (coverage(p, others[i]) > 0.0)
            discard;
    }

    float T = layersT(p, win);
    // Our own soft corner pixels still lie under us, so the neighbours' shadow goes here
    // too: their pass leaves these pixels alone (see above) and without it the corner
    // band stayed lighter than the gap next to it, a thin bright rim. Done in the
    // window's own pass, every share lands under a window and the order does not matter.
    if (ownCov > 0.0) {
        for (int i = 0; i < 12; ++i) {
            if (i >= nOthers)
                break;
            T *= layersT(p, others[i]);
        }
    }
    float a = clamp(1.0 - T, 0.0, 0.999); // colour alpha and fade are in layerA
    if (a <= 0.0)
        discard;

    if (beta <= 0.0) {
        fragColor = vec4(color.rgb * a, a);
        return;
    }

    vec4  bg = texelFetch(bgTex, ivec2(gl_FragCoord.xy) - bgOrigin, 0);
    float L  = dot(bg.rgb, vec3(0.2126, 0.7152, 0.0722));
    if (L < 1e-4) {
        fragColor = vec4(bg.rgb * (1.0 - a), bg.a);
        return;
    }
    // step scaled so a mid-dark pixel (L 0.35) darkens like the plain shadow
    float s  = -log(1.0 - a) * (1.0 - beta * 0.35);
    float c  = log(L) - beta * L - s;
    float Ln = L * exp(-s);
    for (int i = 0; i < 6; ++i)
        Ln = clamp(Ln - (log(Ln) - beta * Ln - c) / (1.0 / Ln - beta), 1e-5, L);
    // the tint of the shadow colour: mix the darkened pixel toward it by how much it went
    vec3 rgb = bg.rgb * (Ln / L);
    rgb      = mix(rgb, color.rgb * dot(rgb, vec3(0.2126, 0.7152, 0.0722)), clamp(1.0 - Ln / L, 0.0, 1.0) * dot(color.rgb, vec3(1.0)) / 3.0);
    fragColor = vec4(rgb, bg.a);
}
)GLSL";

    SP<CShader> g_shader;
    bool        g_shaderFailed = false;
    struct {
        GLint quadSize = -1, win = -1, radius = -1, rp = -1, soft = -1, shadowOff = -1, nLayers = -1, layerR = -1, layerA = -1, power = -1, color = -1, nOthers = -1,
              others = -1, fade = -1, beta = -1, bgTex = -1, bgOrigin = -1;
    } g_u;

    bool ensureShader() {
        if (g_shader)
            return true;
        if (g_shaderFailed)
            return false;
        auto sh = makeShared<CShader>();
        if (!sh->createProgram(Render::GL::gl()->m_shaders->TEXVERTSRC, SHADOW_FRAG, true, true)) {
            g_shaderFailed = true;
            HyprlandAPI::addNotification(PHANDLE, "[hyprshadow] shader failed to compile, using Hyprland's shadow layers", CHyprColor{1.0, 0.5, 0.2, 1.0}, 6000);
            return false;
        }
        const GLuint P = sh->program();
#define HS_U(n) g_u.n = glGetUniformLocation(P, #n)
        HS_U(quadSize); HS_U(win); HS_U(radius); HS_U(rp); HS_U(soft); HS_U(shadowOff); HS_U(nLayers); HS_U(layerR); HS_U(layerA); HS_U(power);
        HS_U(color); HS_U(nOthers); HS_U(others); HS_U(fade); HS_U(beta); HS_U(bgTex); HS_U(bgOrigin);
#undef HS_U
        g_shader = sh;
        return true;
    }

    struct SShadowJob {
        CBox               win;          // own window, framebuffer px (before renderModif)
        std::vector<CBox>  others;       // other windows, same space
        double             radius = 0, roundingPower = 2, soft = 1, range = 1;
        Vector2D           offset;       // px
        std::vector<float> layerR;       // px
        float              layerA = 0, power = 2, beta = 0, fade = 1;
        CHyprColor         color;
    };

    // ---- the copy of what is behind a shadow (bright_boost)
    GLuint g_bgTex = 0, g_bgFbo = 0;
    int    g_bgW = 0, g_bgH = 0;
    GLenum g_bgFormat = 0;
    bool   g_bgFailed = false;

    // copies framebuffer pixels [x0, x1) x [y0, y1) of the bound draw framebuffer into g_bgTex
    bool copyBackground(int x0, int y0, int x1, int y1) {
        if (g_bgFailed)
            return false;
        GLint drawFb = 0, readFb = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFb);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFb);

        // keep float framebuffers (HDR) in float
        GLint compType = GL_UNSIGNED_NORMALIZED;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, drawFb);
        glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, drawFb == 0 ? GL_BACK : GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &compType);
        const GLenum FORMAT = compType == GL_FLOAT ? GL_RGBA16F : GL_RGBA8;

        const int W = x1 - x0, H = y1 - y0;
        if (!g_bgTex || W > g_bgW || H > g_bgH || FORMAT != g_bgFormat) {
            if (!g_bgTex)
                glGenTextures(1, &g_bgTex);
            if (!g_bgFbo)
                glGenFramebuffers(1, &g_bgFbo);
            g_bgW      = std::max(W, g_bgW);
            g_bgH      = std::max(H, g_bgH);
            g_bgFormat = FORMAT;
            glBindTexture(GL_TEXTURE_2D, g_bgTex);
            glTexImage2D(GL_TEXTURE_2D, 0, FORMAT, g_bgW, g_bgH, 0, GL_RGBA, FORMAT == GL_RGBA16F ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_bgFbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_bgTex, 0);
        }

        const GLboolean SCISSOR = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST); // the blit obeys the scissor
        while (glGetError() != GL_NO_ERROR) {
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_bgFbo);
        glBlitFramebuffer(x0, y0, x1, y1, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const bool OK = glGetError() == GL_NO_ERROR;

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFb);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, readFb);
        if (SCISSOR)
            glEnable(GL_SCISSOR_TEST);
        if (!OK) {
            g_bgFailed = true;
            HyprlandAPI::addNotification(PHANDLE, "[hyprshadow] cannot read the framebuffer here, bright_boost is off", CHyprColor{1.0, 0.5, 0.2, 1.0}, 6000);
        }
        return OK;
    }

    // draws the layered shadow; false if our shader is unusable
    bool drawOwn(Render::CRenderContext& ctx, SShadowJob job) {
        if (!ensureShader())
            return false;
        auto*      GL    = Render::GL::gl().get();
        const auto MOD   = ctx.m_data.renderModif.combinedScale();
        ctx.m_data.renderModif.applyToBox(job.win);
        const double RANGE = job.range * MOD;
        // offset layers stay inside Hyprland's outer box: range + |offset| covers them
        const double REACH = RANGE + std::max(std::abs(job.offset.x), std::abs(job.offset.y)) * MOD;
        const CBox   QUAD  = job.win.copy().expand(std::ceil(REACH) + 1).round();

        CRegion drawRegion = ctx.m_data.damage.copy().intersect(QUAD);
        if (ctx.m_data.clipBox.width != 0 && ctx.m_data.clipBox.height != 0)
            drawRegion.intersect(ctx.m_data.clipBox);
        if (drawRegion.empty())
            return true;

        std::vector<float> others;
        for (auto o : job.others) {
            ctx.m_data.renderModif.applyToBox(o);
            if (!o.intersection(QUAD).empty() && others.size() / 4 < (size_t)MAX_OTHERS)
                others.insert(others.end(), {(float)(o.x - QUAD.x), (float)(o.y - QUAD.y), (float)o.w, (float)o.h});
        }
        std::vector<float> layerR;
        for (auto r : job.layerR)
            layerR.push_back((float)(r * MOD));
        layerR.resize(MAX_LAYERS, 1.f);

        Mat3x3 glMatrix = Render::renderer()->projectBoxToTarget(ctx, QUAD);
        glMatrix.transpose();
        auto shader = GL->useShader(g_shader);
        shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_FALSE, glMatrix.getMatrix());
        glUniform2f(g_u.quadSize, (float)QUAD.w, (float)QUAD.h);
        glUniform4f(g_u.win, (float)(job.win.x - QUAD.x), (float)(job.win.y - QUAD.y), (float)job.win.w, (float)job.win.h);
        glUniform1f(g_u.radius, (float)(job.radius * MOD));
        glUniform1f(g_u.rp, (float)job.roundingPower);
        glUniform1f(g_u.soft, (float)(job.soft * MOD));
        glUniform2f(g_u.shadowOff, (float)(job.offset.x * MOD), (float)(job.offset.y * MOD));
        glUniform1i(g_u.nLayers, (int)std::min(job.layerR.size(), (size_t)MAX_LAYERS));
        glUniform1fv(g_u.layerR, MAX_LAYERS, layerR.data());
        glUniform1f(g_u.layerA, job.layerA);
        glUniform1f(g_u.power, job.power);
        glUniform4f(g_u.color, (float)job.color.r, (float)job.color.g, (float)job.color.b, (float)job.color.a);
        glUniform1i(g_u.nOthers, (int)(others.size() / 4));
        if (!others.empty())
            glUniform4fv(g_u.others, (GLsizei)(others.size() / 4), others.data());
        glUniform1f(g_u.fade, job.fade);

        // bright_boost: copy what is behind the drawn region first
        float beta = std::clamp(job.beta, 0.f, 0.95f);
        if (beta > 0.f) {
            // framebuffer pixels of the region, through the same projection the quad uses
            const auto  M   = Render::renderer()->projectBoxToTarget(ctx, QUAD).getMatrix(); // row-major
            GLint       vp[4];
            glGetIntegerv(GL_VIEWPORT, vp);
            const CBox  EXT = drawRegion.getExtents();
            double      fx0 = 1e9, fy0 = 1e9, fx1 = -1e9, fy1 = -1e9;
            for (double cu : {0.0, 1.0})
                for (double cv : {0.0, 1.0}) {
                    const double U = (EXT.x + cu * EXT.w - QUAD.x) / QUAD.w, V = (EXT.y + cv * EXT.h - QUAD.y) / QUAD.h;
                    const double X = (M[0] * U + M[1] * V + M[2]) * 0.5 + 0.5, Y = (M[3] * U + M[4] * V + M[5]) * 0.5 + 0.5;
                    fx0 = std::min(fx0, vp[0] + X * vp[2]); fx1 = std::max(fx1, vp[0] + X * vp[2]);
                    fy0 = std::min(fy0, vp[1] + Y * vp[3]); fy1 = std::max(fy1, vp[1] + Y * vp[3]);
                }
            const int X0 = std::max(vp[0], (int)std::floor(fx0) - 1), Y0 = std::max(vp[1], (int)std::floor(fy0) - 1);
            const int X1 = std::min(vp[0] + vp[2], (int)std::ceil(fx1) + 1), Y1 = std::min(vp[1] + vp[3], (int)std::ceil(fy1) + 1);
            if (X1 <= X0 || Y1 <= Y0 || !copyBackground(X0, Y0, X1, Y1))
                beta = 0.f;
            else {
                GL->setActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, g_bgTex);
                glUniform1i(g_u.bgTex, 0);
                glUniform2i(g_u.bgOrigin, X0, Y0);
            }
        }
        glUniform1f(g_u.beta, beta);

        glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        const auto DRAW = [&]() {
            drawRegion.forEachRect([&](const auto& RECT) {
                GL->scissor(ctx, &RECT, ctx.m_data.transformDamage);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            });
        };

        // bright_boost writes the finished pixel; the plain shadow is premultiplied over
        GL->blend(beta <= 0.f);
        DRAW();
        GL->blend(true);

        glBindVertexArray(0);
        GL->scissor(ctx, (const pixman_box32*)nullptr);
        return true;
    }

    // ---------------------------------------------------------------- hook

    CFunctionHook* g_pHook = nullptr;
    using TRenderFn        = void (*)(void*, Render::CRenderContext&, PHLMONITOR, float const&, const Render::SWindowRenderPresentation&);

    // returns false if nothing was drawn (then the original should run)
    bool drawLayers(CHyprDropShadowDecoration* deco, Render::CRenderContext& ctx, const PHLMONITOR& mon, float a, const Render::SWindowRenderPresentation& presentation) {
        static auto PSIZE   = CConfigValue<Config::INTEGER>("decoration:shadow:range");
        static auto PSCALE  = CConfigValue<Config::FLOAT>("decoration:shadow:scale");
        static auto POFFSET = CConfigValue<Config::VEC2>("decoration:shadow:offset");
        static auto PSHARP  = CConfigValue<Config::BOOL>("decoration:shadow:sharp");
        static auto PPOWER  = CConfigValue<Config::INTEGER>("decoration:shadow:render_power");

        if (!mon || *PSHARP)
            return false;

        const double MSCALE = mon->m_scale;
        const double RANGE  = *PSIZE;
        const float  SCALE  = std::clamp(*PSCALE, 0.f, 1.f);
        if (RANGE <= 0 || SCALE < 0.01f)
            return false;

        const int    LAYERS   = std::clamp((int)std::lround(g_cfgLayers->value()), 2, 10);
        const double CURVE    = std::clamp((double)g_cfgCurve->value(), 0.5, 4.0);
        const float  STRENGTH = std::max(0.f, (float)g_cfgStrength->value());
        const double MINR     = std::clamp((double)g_cfgMinRange->value(), 1.0, RANGE);

        // the outer box stays Hyprland's: the offset may not reach past the spread
        Vector2D OFF((double)(*POFFSET).x, (double)(*POFFSET).y);
        OFF.x = std::clamp(OFF.x, -RANGE, RANGE);
        OFF.y = std::clamp(OFF.y, -RANGE, RANGE);

        const auto DATA = deco->getRenderData(ctx, mon, a, presentation);
        if (!DATA.valid)
            return true; // nothing to draw, getRenderData already said so

        // undo what getRenderData did to the window box: offset, scale, range
        CBox base = DATA.fullBox;
        base.translate(Vector2D((double)(*POFFSET).x, (double)(*POFFSET).y) * -MSCALE);
        base.scaleFromCenter(1.0 / SCALE);
        base.expand(-std::round(RANGE * MSCALE));
        if (base.w < 1 || base.h < 1) {
            deco->reposition(ctx);
            return true;
        }

        // Start the shadow 1 px under the window edge: the window's antialiased edge
        // pixel is half transparent, and with the shadow cut exactly at the edge the
        // bright wallpaper showed through it as a thin light seam around the corners.
        const CBox WINBOX = base; // the window itself, for the bright cap
        base.expand(-std::max(1.0, std::round(MSCALE)));

        const auto GRADIENT = deco->m_gradient.renderState();
        const auto ROUND    = DATA.rounding * MSCALE;

        // Hyprland draws the focused window last, so only its shadow lands on the
        // neighbours and it looks raised above them. With no_overlap the shadow is
        // kept off every other window of the workspace: all windows sit at one level.
        const double CORNERSOFT = std::clamp((double)g_cfgCornerSoft->value(), 0.0, 4.0) * MSCALE;
        const double RADIUS     = std::max({ROUND.topLeft, ROUND.topRight, ROUND.bottomRight, ROUND.bottomLeft});

        SShadowJob   job;
        job.win           = WINBOX;
        job.radius        = RADIUS;
        job.roundingPower = DATA.roundingPower;
        job.soft          = CORNERSOFT;
        job.range         = RANGE * MSCALE;
        job.offset        = OFF * MSCALE;
        job.power         = (float)std::clamp((int)*PPOWER, 1, 4);
        job.color         = GRADIENT.current.m_colors.empty() ? CHyprColor{0, 0, 0, 0.44} : GRADIENT.current.m_colors[0];
        job.layerA        = std::clamp(STRENGTH / LAYERS * (float)job.color.a * a, 0.f, 1.f); // like Hyprland: colour alpha and fade per layer
        job.fade          = a;
        job.beta          = std::clamp((float)g_cfgBrightBoost->value(), 0.f, 0.95f);
        for (int i = 1; i <= LAYERS; ++i)
            job.layerR.push_back(std::max(MINR, RANGE * std::pow((double)i / LAYERS, CURVE)) * MSCALE);
        if (g_cfgNoOverlap->value()) {
            const auto OWNER = deco->m_window.lock();
            if (OWNER && Desktop::windowState()) {
                for (auto const& w : Desktop::windowState()->windows()) {
                    if (!w || w == OWNER || !w->mapped() || w->isHidden() || w->m_workspace != OWNER->m_workspace)
                        continue;
                    // only windows on the same level: a floating window sits above the tiled
                    // ones and casts its shadow on them, and the tiled ones' shadows go under it
                    // floating_no_overlap: two floating windows are on one level too, so the focus (which raises one of them)
                    // does not change whose shadow lands on whom; floating over tiled still casts its shadow
                    if (g_cfgFloatNoOverlap->value() ? (OWNER->isFloating() != w->isFloating()) : (OWNER->isFloating() || w->isFloating()))
                        continue;
                    const auto POS  = w->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                    const auto SIZE = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                    CBox       other{POS + presentation.workspaceOffset + w->presentation().floatingOffset() - mon->m_position, SIZE};
                    job.others.push_back(other.scale(MSCALE).round());
                }
            }
        }

        Render::renderer()->disableScissor();
        const CRegion SAVEDDAMAGE = ctx.m_data.damage;
        if (!drawOwn(ctx, job)) {
            // fallback: Hyprland's shader, one call per layer (no no_overlap, no cap)
            Render::renderer()->blend(true);
            const float LAYERA = a * STRENGTH / LAYERS;
            for (int i = LAYERS; i >= 1; --i) {
                const double E = std::pow((double)i / LAYERS, CURVE);
                const double R = std::max(MINR, RANGE * E);
                CBox         box = base;
                box.expand(std::round(R * MSCALE));
                box.scaleFromCenter(SCALE);
                box.translate(OFF * E * MSCALE).round();
                const int RPX = std::max(1, (int)std::round(R * MSCALE));
                Render::renderer()->drawShadow(ctx, box, ROUND, DATA.roundingPower, RPX, GRADIENT.current, LAYERA, presentation);
            }
        }

        ctx.m_data.damage = SAVEDDAMAGE;
        deco->reposition(ctx); // resets ctx.m_data.currentWindow, like the original
        return true;
    }

    void hkRender(void* thisptr, Render::CRenderContext& ctx, PHLMONITOR pMonitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
        auto* DECO = static_cast<CHyprDropShadowDecoration*>(thisptr);
        if (g_cfgEnabled->value() && drawLayers(DECO, ctx, pMonitor, a, presentation))
            return;
        // disabled, or a case we leave to Hyprland (sharp shadows ...): its own single layer
        ((TRenderFn)g_pHook->m_original)(thisptr, ctx, pMonitor, a, presentation);
    }

    void* findRender() {
        for (auto const& m : HyprlandAPI::findFunctionsByName(PHANDLE, "render"))
            if (m.demangled.find("CHyprDropShadowDecoration::render(") != std::string::npos)
                return m.address;
        return nullptr;
    }
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    const std::string HASH = __hyprland_api_get_hash();
    if (HASH != __hyprland_api_get_client_hash()) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprshadow] Version mismatch (headers ≠ running Hyprland), not loading.", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hyprshadow] version mismatch");
    }

    using namespace Config::Values;
    g_cfgEnabled  = makeShared<CBoolValue>("plugin:hyprshadow:enabled", "Layered shadows (off = Hyprland's single layer)", true);
    g_cfgLayers   = makeShared<CFloatValue>("plugin:hyprshadow:layers", "Number of layers, 2..10", 6.0);
    g_cfgCurve    = makeShared<CFloatValue>("plugin:hyprshadow:curve", "Easing exponent of spread / offset: 1 linear, 2 quad, 3 cubic", 2.0);
    g_cfgStrength = makeShared<CFloatValue>("plugin:hyprshadow:strength", "Total darkness, multiplier on the shadow color alpha", 3.0);
    g_cfgNoOverlap = makeShared<CBoolValue>("plugin:hyprshadow:no_overlap", "Keep shadows off other windows: the focused window does not look raised", true);
    g_cfgCornerSoft = makeShared<CFloatValue>("plugin:hyprshadow:corner_soft", "Half-width of the windows' antialiased corner edge (logical px), hyprglass edge_aa / 2", 1.5);
    g_cfgBrightCap = makeShared<CFloatValue>("plugin:hyprshadow:bright_cap", "Unused (replaced by bright_boost)", 0.0);
    g_cfgBrightBoost = makeShared<CFloatValue>("plugin:hyprshadow:bright_boost", "How much more the shadow darkens a bright background than a dark one, keeping hue and texture (0..0.95); 0 = plain shadow", 0.9);
    g_cfgFloatNoOverlap = makeShared<CBoolValue>("plugin:hyprshadow:floating_no_overlap", "no_overlap also between floating windows: the focus does not change the shadows", true);
    g_cfgMinRange = makeShared<CFloatValue>("plugin:hyprshadow:min_range", "Spread of the innermost (contact) layer, logical px", 2.0);

    for (auto const& v : std::initializer_list<SP<IValue>>{g_cfgEnabled, g_cfgLayers, g_cfgCurve, g_cfgStrength, g_cfgMinRange, g_cfgNoOverlap, g_cfgCornerSoft, g_cfgBrightCap, g_cfgBrightBoost, g_cfgFloatNoOverlap})
        HyprlandAPI::addConfigValueV2(PHANDLE, v);

    void* addr = findRender();
    if (!addr) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprshadow] CHyprDropShadowDecoration::render not found, not loading.", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hyprshadow] render not found");
    }
    g_pHook = HyprlandAPI::createFunctionHook(PHANDLE, addr, reinterpret_cast<void*>(&hkRender));
    if (!g_pHook || !g_pHook->hook()) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprshadow] failed to hook render.", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hyprshadow] hook failed");
    }

    HyprlandAPI::reloadConfig();

    return {"hyprshadow", "Layered smooth window shadows", "erdem", "3.3"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    // the hook is removed by Hyprland when the plugin unloads; nothing of ours is held by windows.
    // The program and the background copy are ours: free them while the GL context is current.
    if (Render::GL::gl() && (g_shader || g_bgFbo || g_bgTex))
        Render::GL::gl()->makeEGLCurrent();
    if (g_shader && Render::GL::gl())
        g_shader->destroy();
    g_shader.reset();
    if (Render::GL::gl()) {
        if (g_bgFbo)
            glDeleteFramebuffers(1, &g_bgFbo);
        if (g_bgTex)
            glDeleteTextures(1, &g_bgTex);
    }
    g_bgFbo = g_bgTex = 0;
}
