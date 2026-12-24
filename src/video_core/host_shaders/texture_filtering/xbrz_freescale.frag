// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

//? #version 430 core
precision mediump float;

layout(location = 0) in vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

layout(binding = 0) uniform sampler2D tex;

#ifdef VULKAN
layout(push_constant) uniform PushConstants {
    layout(offset = 16) float scale;
};
#else
layout(location = 2) uniform float scale;
#endif

const int BLEND_NONE = 0;
const int BLEND_NORMAL = 1;
const int BLEND_DOMINANT = 2;
const int BLEND_ROUND = 3; // the tip of the corner only, never a whole edge
const float LUMINANCE_WEIGHT = 1.0;
const float EQUAL_COLOR_TOLERANCE = 30.0 / 255.0;
const float STEEP_DIRECTION_THRESHOLD = 2.2;
const float DOMINANT_DIRECTION_THRESHOLD = 3.6;
const float TIE = 0.01;

float ColorDist(vec4 a, vec4 b) {
    // https://en.wikipedia.org/wiki/YCbCr#ITU-R_BT.2020_conversion
    const vec3 K = vec3(0.2627, 0.6780, 0.0593);
    const mat3 MATRIX = mat3(K, -.5 * K.r / (1.0 - K.b), -.5 * K.g / (1.0 - K.b), .5, .5,
                             -.5 * K.g / (1.0 - K.r), -.5 * K.b / (1.0 - K.r));
    vec4 diff = a - b;
    vec3 YCbCr = diff.rgb * MATRIX;
    // LUMINANCE_WEIGHT is currently 1, otherwise y would be multiplied by it
    float d = length(YCbCr);
    return sqrt(a.a * b.a * d * d + diff.a * diff.a);
}

bool IsPixEqual(const vec4 pixA, const vec4 pixB) {
    return ColorDist(pixA, pixB) < EQUAL_COLOR_TOLERANCE;
}

float GetLeftRatio(vec2 center, vec2 origin, vec2 direction) {
    vec2 P0 = center - origin;
    vec2 proj = direction * (dot(P0, direction) / dot(direction, direction));
    vec2 distv = P0 - proj;
    vec2 orth = vec2(-direction.y, direction.x);
    float side = sign(dot(P0, orth));
    float v = side * length(distv * scale);
    return smoothstep(-sqrt(2.0) / 2.0, sqrt(2.0) / 2.0, v);
}

// ---- Pixel art (Azahar-Link): small figures as in the Game Boy games of the Virtual Console ----

highp vec2 center_coord;
highp vec2 texel;
bool outline_end = false; // this pixel is the end of such an outline (see PixelArt)

vec4 At(vec2 offset) {
    return textureLod(tex, center_coord + offset * texel, 0.0);
}

float Light(vec4 c) {
    return dot(c.rgb, vec3(0.2627, 0.6780, 0.0593));
}

// An eye: p and the pixel next to it, all around them one light color but for q - and q is hair
// (filled with a middle shade next to it, or more than a line thick), not the stroke of a letter
bool IsEye(vec2 p, vec2 q, vec4 dark, vec4 bright) {
    vec2 step_to = vec2(0.0);
    int count = 0;
    for (int i = 0; i < 4; ++i) {
        vec2 d = i == 0 ? vec2(1.0, 0.0) : i == 1 ? vec2(-1.0, 0.0) : i == 2 ? vec2(0.0, 1.0)
                                                                         : vec2(0.0, -1.0);
        if (At(p + d) == dark) {
            step_to = d;
            ++count;
        }
    }
    if (count != 1) {
        return false;
    }
    vec2 side = vec2(step_to.y, step_to.x);
    for (int along = -1; along <= 2; ++along) {
        for (int across = -1; across <= 1; ++across) {
            vec2 o = p + step_to * float(along) + side * float(across);
            if ((across == 0 && (along == 0 || along == 1)) || distance(o, q) < 0.5) {
                continue;
            }
            if (At(o) != bright) {
                return false;
            }
        }
    }
    float light_dark = Light(dark);
    float light_bright = Light(bright);
    for (int i = 0; i < 4; ++i) {
        vec2 d = i == 0 ? vec2(1.0, 0.0) : i == 1 ? vec2(-1.0, 0.0) : i == 2 ? vec2(0.0, 1.0)
                                                                         : vec2(0.0, -1.0);
        vec4 c = At(q + d);
        float l = Light(c);
        if (l > light_dark + 0.1 && l < light_bright - 0.05) {
            return true;
        }
        vec2 e = vec2(d.y, d.x);
        if (c == dark && ((At(q + e) == dark && At(q + d + e) == dark) ||
                          (At(q - e) == dark && At(q + d - e) == dark))) {
            return true;
        }
    }
    return false;
}

// An ear or a hand: p and the pixel next to it, a bar that touches the head or the body (more than
// a line, so no round letter) with both ends across a corner, on the side where q is
bool IsEar(vec2 p, vec2 q, vec4 dark) {
    vec2 along = vec2(0.0, q.y - p.y);
    vec2 side = vec2(q.x - p.x, 0.0);
    if (At(p - along) != dark) { // the bar goes away from q
        along = vec2(q.x - p.x, 0.0);
        side = vec2(0.0, q.y - p.y);
        if (At(p - along) != dark) {
            return false;
        }
    }
    vec2 other = p - along;
    if (At(p + along) == dark || At(p + side) == dark || At(p - side) == dark ||
        At(other - along) == dark || At(other + side) == dark || At(other - side) == dark) {
        return false;
    }
    vec2 q2 = other - along + side;
    vec2 body = q + side;
    vec2 body2 = q2 + side;
    return At(q2) == dark && At(body) == dark && At(body2) == dark &&
           (At(body + along) == dark || At(body - along) == dark) &&
           (At(body2 + along) == dark || At(body2 - along) == dark);
}

bool GoesOn(vec2 p, vec4 c) {
    return At(p + vec2(1.0, 0.0)) == c || At(p - vec2(1.0, 0.0)) == c ||
           At(p + vec2(0.0, 1.0)) == c || At(p - vec2(0.0, 1.0)) == c;
}

// The corner of this pixel towards d, where two dark and two light pixels (each two the same
// color) meet crosswise:
// - an eye stays apart from the hair, which xBRZ would join
// - an ear or a hand stays a bump of its own, with the gaps next to it
// - when both ways weigh the same, xBRZ joins neither and leaves a hard edge: the dark outline
//   goes on, but only the tip of the corner is rounded, so gaps stay as deep as they are. Dither
//   patterns stay as they are.
// normal: what xBRZ says, difference: between the weights of both ways
int PixelArt(int normal, vec2 d, vec4 e, vec4 i, vec4 f, vec4 h, float difference) {
    if (e != i || f != h || e.a != f.a || e.a < 0.5) {
        return normal;
    }
    float light_e = Light(e);
    float light_f = Light(f);
    if (min(light_e, light_f) > 0.25 || abs(light_e - light_f) < 0.25) {
        return normal;
    }
    bool own = light_e < light_f; // this pixel is one of the dark ones
    vec4 dark = own ? e : f;
    vec4 bright = own ? f : e;
    vec2 p = own ? vec2(0.0) : vec2(d.x, 0.0);
    vec2 q = own ? d : vec2(0.0, d.y);
    if (IsEye(p, q, dark, bright) || IsEye(q, p, dark, bright)) {
        return own ? BLEND_NORMAL : BLEND_NONE;
    }
    bool ear = IsEar(p, q, dark);
    if (ear || IsEar(q, p, dark)) {
        outline_end = outline_end || (own && ear); // (p is this pixel then)
        return own ? BLEND_NONE : BLEND_ROUND;
    }
    if (abs(difference) < TIE && GoesOn(p, dark) && GoesOn(q, dark)) {
        outline_end = outline_end || own;
        return own ? BLEND_NONE : BLEND_ROUND;
    }
    return normal;
}

#define P(x, y) textureOffset(tex, coord, ivec2(x, y))

void main() {
    vec2 source_size = vec2(textureSize(tex, 0));
    vec2 pos = fract(tex_coord * source_size) - vec2(0.5, 0.5);
    vec2 coord = tex_coord - pos / source_size;
    center_coord = coord;
    texel = 1.0 / source_size;

    //---------------------------------------
    // Input Pixel Mapping:  -|x|x|x|-
    //                       x|A|B|C|x
    //                       x|D|E|F|x
    //                       x|G|H|I|x
    //                       -|x|x|x|-
    vec4 A = P(-1, -1);
    vec4 B = P(0, -1);
    vec4 C = P(1, -1);
    vec4 D = P(-1, 0);
    vec4 E = P(0, 0);
    vec4 F = P(1, 0);
    vec4 G = P(-1, 1);
    vec4 H = P(0, 1);
    vec4 I = P(1, 1);
    // blendResult Mapping: x|y|
    //                      w|z|
    ivec4 blendResult = ivec4(BLEND_NONE, BLEND_NONE, BLEND_NONE, BLEND_NONE);
    // Preprocess corners
    // Pixel Tap Mapping: -|-|-|-|-
    //                    -|-|B|C|-
    //                    -|D|E|F|x
    //                    -|G|H|I|x
    //                    -|-|x|x|-
    if (!((E == F && H == I) || (E == H && F == I))) {
        float dist_H_F = ColorDist(G, E) + ColorDist(E, C) + ColorDist(P(0, 2), I) +
                         ColorDist(I, P(2, 0)) + (4.0 * ColorDist(H, F));
        float dist_E_I = ColorDist(D, H) + ColorDist(H, P(1, 2)) + ColorDist(B, F) +
                         ColorDist(F, P(2, 1)) + (4.0 * ColorDist(E, I));
        bool dominantGradient = (DOMINANT_DIRECTION_THRESHOLD * dist_H_F) < dist_E_I;
        blendResult.z = ((dist_H_F < dist_E_I) && E != F && E != H)
                            ? ((dominantGradient) ? BLEND_DOMINANT : BLEND_NORMAL)
                            : BLEND_NONE;
        blendResult.z = PixelArt(blendResult.z, vec2(1.0, 1.0), E, I, F, H,
                                 dist_H_F - dist_E_I);
    }
    // Pixel Tap Mapping: -|-|-|-|-
    //                    -|A|B|-|-
    //                    x|D|E|F|-
    //                    x|G|H|I|-
    //                    -|x|x|-|-
    if (!((D == E && G == H) || (D == G && E == H))) {
        float dist_G_E = ColorDist(P(-2, 1), D) + ColorDist(D, B) + ColorDist(P(-1, 2), H) +
                         ColorDist(H, F) + (4.0 * ColorDist(G, E));
        float dist_D_H = ColorDist(P(-2, 0), G) + ColorDist(G, P(0, 2)) + ColorDist(A, E) +
                         ColorDist(E, I) + (4.0 * ColorDist(D, H));
        bool dominantGradient = (DOMINANT_DIRECTION_THRESHOLD * dist_D_H) < dist_G_E;
        blendResult.w = ((dist_G_E > dist_D_H) && E != D && E != H)
                            ? ((dominantGradient) ? BLEND_DOMINANT : BLEND_NORMAL)
                            : BLEND_NONE;
        blendResult.w = PixelArt(blendResult.w, vec2(-1.0, 1.0), E, G, D, H,
                                 dist_G_E - dist_D_H);
    }
    // Pixel Tap Mapping: -|-|x|x|-
    //                    -|A|B|C|x
    //                    -|D|E|F|x
    //                    -|-|H|I|-
    //                    -|-|-|-|-
    if (!((B == C && E == F) || (B == E && C == F))) {
        float dist_E_C = ColorDist(D, B) + ColorDist(B, P(1, -2)) + ColorDist(H, F) +
                         ColorDist(F, P(2, -1)) + (4.0 * ColorDist(E, C));
        float dist_B_F = ColorDist(A, E) + ColorDist(E, I) + ColorDist(P(0, -2), C) +
                         ColorDist(C, P(2, 0)) + (4.0 * ColorDist(B, F));
        bool dominantGradient = (DOMINANT_DIRECTION_THRESHOLD * dist_B_F) < dist_E_C;
        blendResult.y = ((dist_E_C > dist_B_F) && E != B && E != F)
                            ? ((dominantGradient) ? BLEND_DOMINANT : BLEND_NORMAL)
                            : BLEND_NONE;
        blendResult.y = PixelArt(blendResult.y, vec2(1.0, -1.0), E, C, F, B,
                                 dist_E_C - dist_B_F);
    }
    // Pixel Tap Mapping: -|x|x|-|-
    //                    x|A|B|C|-
    //                    x|D|E|F|-
    //                    -|G|H|-|-
    //                    -|-|-|-|-
    if (!((A == B && D == E) || (A == D && B == E))) {
        float dist_D_B = ColorDist(P(-2, 0), A) + ColorDist(A, P(0, -2)) + ColorDist(G, E) +
                         ColorDist(E, C) + (4.0 * ColorDist(D, B));
        float dist_A_E = ColorDist(P(-2, -1), D) + ColorDist(D, H) + ColorDist(P(-1, -2), B) +
                         ColorDist(B, F) + (4.0 * ColorDist(A, E));
        bool dominantGradient = (DOMINANT_DIRECTION_THRESHOLD * dist_D_B) < dist_A_E;
        blendResult.x = ((dist_D_B < dist_A_E) && E != D && E != B)
                            ? ((dominantGradient) ? BLEND_DOMINANT : BLEND_NORMAL)
                            : BLEND_NONE;
        blendResult.x = PixelArt(blendResult.x, vec2(-1.0, -1.0), E, A, D, B,
                                 dist_D_B - dist_A_E);
    }
    // An ear or a hand is a short bar at the head or the body: rounded, not cut to a point
    if (outline_end) {
        blendResult = min(blendResult, ivec4(BLEND_NORMAL)) * BLEND_ROUND;
    }
    vec4 res = E;
    // Pixel Tap Mapping: -|-|-|-|-
    //                    -|-|B|C|-
    //                    -|D|E|F|x
    //                    -|G|H|I|x
    //                    -|-|x|x|-
    if (blendResult.z != BLEND_NONE) {
        float dist_F_G = ColorDist(F, G);
        float dist_H_C = ColorDist(H, C);
        bool doLineBlend = (blendResult.z == BLEND_DOMINANT ||
                            !(blendResult.z == BLEND_ROUND ||
                              (blendResult.y != BLEND_NONE && !IsPixEqual(E, G)) ||
                              (blendResult.w != BLEND_NONE && !IsPixEqual(E, C)) ||
                              (IsPixEqual(G, H) && IsPixEqual(H, I) && IsPixEqual(I, F) &&
                               IsPixEqual(F, C) && !IsPixEqual(E, I))));
        vec2 origin = vec2(0.0, 1.0 / sqrt(2.0));
        vec2 direction = vec2(1.0, -1.0);
        if (doLineBlend) {
            bool haveShallowLine =
                (STEEP_DIRECTION_THRESHOLD * dist_F_G <= dist_H_C) && E != G && D != G;
            bool haveSteepLine =
                (STEEP_DIRECTION_THRESHOLD * dist_H_C <= dist_F_G) && E != C && B != C;
            origin = haveShallowLine ? vec2(0.0, 0.25) : vec2(0.0, 0.5);
            direction.x += haveShallowLine ? 1.0 : 0.0;
            direction.y -= haveSteepLine ? 1.0 : 0.0;
        }
        vec4 blendPix = mix(H, F, step(ColorDist(E, F), ColorDist(E, H)));
        res = mix(res, blendPix, GetLeftRatio(pos, origin, direction));
    }
    // Pixel Tap Mapping: -|-|-|-|-
    //                    -|A|B|-|-
    //                    x|D|E|F|-
    //                    x|G|H|I|-
    //                    -|x|x|-|-
    if (blendResult.w != BLEND_NONE) {
        float dist_H_A = ColorDist(H, A);
        float dist_D_I = ColorDist(D, I);
        bool doLineBlend = (blendResult.w == BLEND_DOMINANT ||
                            !(blendResult.w == BLEND_ROUND ||
                              (blendResult.z != BLEND_NONE && !IsPixEqual(E, A)) ||
                              (blendResult.x != BLEND_NONE && !IsPixEqual(E, I)) ||
                              (IsPixEqual(A, D) && IsPixEqual(D, G) && IsPixEqual(G, H) &&
                               IsPixEqual(H, I) && !IsPixEqual(E, G))));
        vec2 origin = vec2(-1.0 / sqrt(2.0), 0.0);
        vec2 direction = vec2(1.0, 1.0);
        if (doLineBlend) {
            bool haveShallowLine =
                (STEEP_DIRECTION_THRESHOLD * dist_H_A <= dist_D_I) && E != A && B != A;
            bool haveSteepLine =
                (STEEP_DIRECTION_THRESHOLD * dist_D_I <= dist_H_A) && E != I && F != I;
            origin = haveShallowLine ? vec2(-0.25, 0.0) : vec2(-0.5, 0.0);
            direction.y += haveShallowLine ? 1.0 : 0.0;
            direction.x += haveSteepLine ? 1.0 : 0.0;
        }
        origin = origin;
        direction = direction;
        vec4 blendPix = mix(H, D, step(ColorDist(E, D), ColorDist(E, H)));
        res = mix(res, blendPix, GetLeftRatio(pos, origin, direction));
    }
    // Pixel Tap Mapping: -|-|x|x|-
    //                    -|A|B|C|x
    //                    -|D|E|F|x
    //                    -|-|H|I|-
    //                    -|-|-|-|-
    if (blendResult.y != BLEND_NONE) {
        float dist_B_I = ColorDist(B, I);
        float dist_F_A = ColorDist(F, A);
        bool doLineBlend = (blendResult.y == BLEND_DOMINANT ||
                            !(blendResult.y == BLEND_ROUND ||
                              (blendResult.x != BLEND_NONE && !IsPixEqual(E, I)) ||
                              (blendResult.z != BLEND_NONE && !IsPixEqual(E, A)) ||
                              (IsPixEqual(I, F) && IsPixEqual(F, C) && IsPixEqual(C, B) &&
                               IsPixEqual(B, A) && !IsPixEqual(E, C))));
        vec2 origin = vec2(1.0 / sqrt(2.0), 0.0);
        vec2 direction = vec2(-1.0, -1.0);
        if (doLineBlend) {
            bool haveShallowLine =
                (STEEP_DIRECTION_THRESHOLD * dist_B_I <= dist_F_A) && E != I && H != I;
            bool haveSteepLine =
                (STEEP_DIRECTION_THRESHOLD * dist_F_A <= dist_B_I) && E != A && D != A;
            origin = haveShallowLine ? vec2(0.25, 0.0) : vec2(0.5, 0.0);
            direction.y -= haveShallowLine ? 1.0 : 0.0;
            direction.x -= haveSteepLine ? 1.0 : 0.0;
        }
        vec4 blendPix = mix(F, B, step(ColorDist(E, B), ColorDist(E, F)));
        res = mix(res, blendPix, GetLeftRatio(pos, origin, direction));
    }
    // Pixel Tap Mapping: -|x|x|-|-
    //                    x|A|B|C|-
    //                    x|D|E|F|-
    //                    -|G|H|-|-
    //                    -|-|-|-|-
    if (blendResult.x != BLEND_NONE) {
        float dist_D_C = ColorDist(D, C);
        float dist_B_G = ColorDist(B, G);
        bool doLineBlend = (blendResult.x == BLEND_DOMINANT ||
                            !(blendResult.x == BLEND_ROUND ||
                              (blendResult.w != BLEND_NONE && !IsPixEqual(E, C)) ||
                              (blendResult.y != BLEND_NONE && !IsPixEqual(E, G)) ||
                              (IsPixEqual(C, B) && IsPixEqual(B, A) && IsPixEqual(A, D) &&
                               IsPixEqual(D, G) && !IsPixEqual(E, A))));
        vec2 origin = vec2(0.0, -1.0 / sqrt(2.0));
        vec2 direction = vec2(-1.0, 1.0);
        if (doLineBlend) {
            bool haveShallowLine =
                (STEEP_DIRECTION_THRESHOLD * dist_D_C <= dist_B_G) && E != C && F != C;
            bool haveSteepLine =
                (STEEP_DIRECTION_THRESHOLD * dist_B_G <= dist_D_C) && E != G && H != G;
            origin = haveShallowLine ? vec2(0.0, -0.25) : vec2(0.0, -0.5);
            direction.x -= haveShallowLine ? 1.0 : 0.0;
            direction.y += haveSteepLine ? 1.0 : 0.0;
        }
        vec4 blendPix = mix(D, B, step(ColorDist(E, B), ColorDist(E, D)));
        res = mix(res, blendPix, GetLeftRatio(pos, origin, direction));
    }
    frag_color = res;
}
