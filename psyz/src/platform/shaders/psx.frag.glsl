#version 450

layout(location = 0) in vec4 vertexColor;
layout(location = 1) in vec2 rawUV;
layout(location = 2) flat in uint tpage;
layout(location = 3) flat in uint clut;
layout(location = 4) flat in uint textureMode;
layout(location = 5) flat in uint subPixelMask;
layout(location = 6) flat in uint texelShift;
layout(location = 7) flat in uint indexShift;
layout(location = 8) flat in uint indexMask;
layout(location = 9) flat in uint dither;
layout(location = 10) flat in ivec2 pageBase;
layout(location = 11) flat in uvec4 texWindow;
layout(location = 12) flat in uint polygon;
layout(location = 13) flat in uint model;
layout(location = 14) flat in vec4 uvBounds;
layout(location = 15) in vec3 hdUV;
layout(location = 16) flat in ivec4 nativeOriginUV;
layout(location = 17) flat in ivec4 nativeOriginRGB;
layout(location = 18) flat in uvec4 nativeGradientUV;
layout(location = 19) flat in uvec4 nativeGradientRG;
layout(location = 20) flat in uvec2 nativeGradientB;
layout(location = 21) flat in ivec4 nativeCoverageAB;
layout(location = 22) flat in ivec3 nativeCoverageC;

layout(set = 2, binding = 0) uniform sampler2D texVram;
layout(set = 2, binding = 1) uniform sampler2D texBlend;
layout(set = 2, binding = 2) uniform sampler2D texHD;
layout(set = 3, binding = 0) uniform PassMode { uvec4 passMode; };

// Presentation-only margins can use different tile grids for the same RGB
// surface. Quantize the interpolation phase before integer filtering so atlas
// placement cannot change a half-way color rounding decision.
vec4 sampleMarginMaterial() {
    ivec2 size = textureSize(texHD, 0);
    // Margin UVs are cell-local. Their integer atlas origin travels flat in
    // uvBounds.xy, avoiding precision loss from interpolating large UVs.
    ivec2 fixedUV = ivec2(floor((hdUV.xy - 0.5) * 256.0 + 0.5));
    ivec2 base = (fixedUV >> 8) + ivec2(uvBounds.xy);
    uvec2 f = uvec2(fixedUV & 255);
    uvec4 a = uvec4(floor(texelFetch(texHD, clamp(base, ivec2(0), size-1), 0)*255.0+0.5));
    uvec4 b = uvec4(floor(texelFetch(texHD, clamp(base+ivec2(1,0), ivec2(0), size-1), 0)*255.0+0.5));
    uvec4 c = uvec4(floor(texelFetch(texHD, clamp(base+ivec2(0,1), ivec2(0), size-1), 0)*255.0+0.5));
    uvec4 d = uvec4(floor(texelFetch(texHD, clamp(base+ivec2(1,1), ivec2(0), size-1), 0)*255.0+0.5));
    uvec4 color = (a*(256u-f.x)*(256u-f.y) + b*f.x*(256u-f.y) +
                  c*(256u-f.x)*f.y + d*f.x*f.y + 32768u) >> 16;
    return vec4(color)/255.0;
}

bool nativeAffineAttributes() {
    return polygon != 0u && passMode.y == 1u && passMode.z != 0u && nativeOriginRGB.w != 0;
}

uvec2 signedProduct(int x, int y) {
    // Two-word multiplication uses ordinary 32-bit operations on every
    // backend, including HLSL targets without imulExtended/shaderInt64.
    uint a = x < 0 ? 0u-uint(x) : uint(x);
    uint b = y < 0 ? 0u-uint(y) : uint(y);
    uint p0 = (a&65535u)*(b&65535u);
    uint p1 = (a&65535u)*(b>>16u), p2 = (a>>16u)*(b&65535u);
    uint lo = p0+(p1<<16u);
    uint hi = (a>>16u)*(b>>16u)+(p1>>16u)+uint(lo<p0);
    uint next = lo+(p2<<16u);
    hi += (p2>>16u)+uint(next<lo);
    lo = next;
    if ((x<0)!=(y<0)) { lo=0u-lo; hi=~hi+uint(lo==0u); }
    return uvec2(lo,hi);
}

bool outsideNativeEdge(ivec2 a, ivec2 b, ivec2 p) {
    uvec2 x = signedProduct(p.x-a.x, b.y-a.y);
    uvec2 y = signedProduct(p.y-a.y, b.x-a.x);
    uint low = x.x-y.x, high = x.y-y.y-uint(x.x<y.x);
    bool positive = int(high)>0 || (high==0u && low!=0u);
    bool zero = high==0u && low==0u;
    bool topLeft = b.y<a.y || (b.y==a.y && b.x>a.x);
    return positive || (zero && !topLeft);
}

uint nativeQ12(int origin, uvec2 gradient, ivec2 delta) {
    // Modular integer arithmetic retains the low Q12 word, including negative
    // slopes, without relying on floating-point plane setup or fused rounding.
    return uint(origin) + gradient.x * uint(delta.x) + gradient.y * uint(delta.y);
}

vec3 nativeColorValue() {
    ivec2 delta = ivec2(gl_FragCoord.xy) - nativeOriginUV.xy;
    uvec3 fixedColor = uvec3(nativeQ12(nativeOriginRGB.x, nativeGradientRG.xy, delta),
                            nativeQ12(nativeOriginRGB.y, nativeGradientRG.zw, delta),
                            nativeQ12(nativeOriginRGB.z, nativeGradientB, delta));
    return vec3(ivec3(fixedColor)) / 4096.0;
}

float attributeRoundingBias() {
    // Native 1:1 polygon attributes occupy a 1/4096 lattice. Half an LSB
    // repairs floating interpolation just below an exact integer without
    // rounding the preceding representable value up to it.
    return polygon != 0u && passMode.y == 1u && passMode.z != 0u
        ? 1.0 / 8192.0 : 0.0;
}

// Above 1x a corner's UV is exactly its texel's edge. A face painted from one
// texel has that UV everywhere, and perspective interpolation lands on either
// side of it: half its pixels showed the texel before. Far above the
// interpolation error, far below anything visible.
float polygonTexelBias() {
    return passMode.y > 1u ? 1.0 / 256.0 : attributeRoundingBias();
}

ivec2 resolvePosition() {
    // PS1 interpolates at integer pixel coordinates, the GPU at pixel centres.
    vec2 uv = polygon != 0u ? rawUV + polygonTexelBias() :
        rawUV - 0.5 * (dFdx(rawUV) + dFdy(rawUV)) + 1.0 / 512.0;
    ivec2 position = ivec2(floor(uv));
    if (nativeAffineAttributes()) {
        ivec2 delta = ivec2(gl_FragCoord.xy) - nativeOriginUV.xy;
        uvec2 fixedUV = uvec2(nativeQ12(nativeOriginUV.z, nativeGradientUV.xy, delta),
                             nativeQ12(nativeOriginUV.w, nativeGradientUV.zw, delta));
        position = ivec2(fixedUV) >> 12;
    }
    // A sprite reads only its own texels: a squeezed sprite's edge can cut
    // a pixel whose left side lies outside it.
    if (polygon == 0u) position = clamp(position, ivec2(uvBounds.xy), ivec2(uvBounds.zw));
    return position;
}

// Where the room sprite texel at `position` starts in the atlas, four atlas
// pixels to a texel. The PS1 texel comes from a pixel's left/top edge and the
// material from its centre. Where a game pixel is not a whole number of output
// pixels (the widescreen squeeze at most scales, interpolated camera steps), a
// texel boundary can fall between the two. Reading the reference at the centre
// then compared neighbouring texels, and that column fell back to the original.
vec2 atlasTexel(ivec2 position) {
    vec2 pixel = hdUV.xy * vec2(textureSize(texHD, 0));
    return polygon != 0u ? floor(pixel)
                         : floor(pixel + (vec2(position) - rawUV) * 4.0 + 0.5);
}

ivec2 referencePixel(vec2 texel) {
    return ivec2(texel) + ivec2(polygon != 0u ? 0 : 1) +
           ivec2(0, textureSize(texHD, 0).y / 2);
}

// The material under a pixel, kept inside the texel that owns its coverage:
// the neighbour may be another layer's cutout, painted with unrelated art.
vec2 materialUV(vec2 texel) {
    vec2 size = vec2(textureSize(texHD, 0));
    vec2 pixel = hdUV.xy * size;
    // A centre on the boundary itself (6x widescreen) counts as outside.
    bvec2 inside = bvec2(pixel.x > texel.x + 0.02 && pixel.x < texel.x + 3.98,
                         pixel.y > texel.y + 0.02 && pixel.y < texel.y + 3.98);
    if (polygon != 0u || all(inside)) return hdUV.xy;
    return mix(clamp(pixel, texel + 0.5, texel + 3.5), pixel, inside) / size;
}

layout(location = 0) out vec4 FragColor;

uint rgb5551ToU16(vec4 c) {
    uint r = uint(c.r * 31.0 + 0.5);
    uint g = uint(c.g * 31.0 + 0.5);
    uint b = uint(c.b * 31.0 + 0.5);
    uint a = uint(c.a + 0.5);
    return r | (g << 5u) | (b << 10u) | (a << 15u);
}

const mat4 ditherMatrix = mat4(
    -4.0, +0.0, -3.0, +1.0,
    +2.0, -2.0, +3.0, -1.0,
    -3.0, +1.0, -4.0, +0.0,
    +3.0, -1.0, +2.0, -2.0);
vec3 applyDither(vec3 c) {
    // Explicit Off is a display enhancement; Auto retains PS1 RGB555.
    if ((passMode.w & 2u) != 0u) return clamp(c, 0.0, 1.0);
    if (dither == 0u) return clamp(floor(c * 255.0 / 8.0), 0.0, 31.0) / 31.0;
    // passMode.w bits 8-11: the matrix's origin (x, y), where widescreen
    // moved the room by part of a game pixel, so the room keeps its dither.
    int dx = (int(gl_FragCoord.x) - int((passMode.w >> 8u) & 3u)) & 3;
    int dy = (int(gl_FragCoord.y) - int((passMode.w >> 10u) & 3u)) & 3;
    float off = ditherMatrix[dy][dx];
    vec3 c8 = c * 255.0 + off;
    vec3 c5 = clamp(floor(c8 / 8.0), 0.0, 31.0);
    return c5 / 31.0;
}

vec4 fetchModelTexel(ivec2 position) {
    uvec2 wrapped=(uvec2(position)&uvec2(255u));
    ivec2 texel=ivec2((wrapped&texWindow.xy)|texWindow.zw);
    if (textureMode==1u) return texelFetch(texVram,pageBase+texel,0);
    uint subPixel=uint(texel.x)&subPixelMask;
    ivec2 texelPos=ivec2(texel.x>>texelShift,texel.y);
    uint word16=rgb5551ToU16(texelFetch(texVram,pageBase+texelPos,0));
    uint index=(word16>>(subPixel*indexShift))&indexMask;
    ivec2 base=ivec2((clut%64u)*16u,clut/64u);
    return texelFetch(texVram,base+ivec2(index,0),0);
}

void main() {
    if (nativeAffineAttributes()) {
        ivec2 a = nativeCoverageAB.xy, b = nativeCoverageAB.zw;
        ivec2 c = nativeCoverageC.xy, p = ivec2(gl_FragCoord.xy);
        if (nativeCoverageC.z < 0) { ivec2 swap = b; b = c; c = swap; }
        if (nativeCoverageC.z == 0 || outsideNativeEdge(a,b,p) ||
            outsideNativeEdge(b,c,p) || outsideNativeEdge(c,a,p)) discard;
    }
    // Outpainted room margins are presentation-only. They must never reach
    // the native target, even if camera motion moves a margin into its bounds.
    // Explicit queued dialogue glyph: new alpha is presentation-only.
    // BLEND_ADD consumes premultiplied color + source coverage. Raw VRAM
    // retains exactly the original sprite/palette/mask behavior below.
    if(hdUV.z>3.5 && hdUV.z<4.5 && passMode.y>1u){
        if(passMode.x==1u)discard;
        vec4 glyph=texture(texHD,hdUV.xy);
        vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
        FragColor=vec4(clamp(glyph.rgb*tint,0.0,1.0)*glyph.a,glyph.a);return;
    }
    if (hdUV.z>1.5 && hdUV.z<3.5) {
        if (hdUV.z>2.5 || passMode.y<=1u) discard;
        vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
        vec4 material=sampleMarginMaterial();
        if (material.a<0.5) discard;
        FragColor=vec4(clamp(material.rgb*tint,0.0,1.0),passMode.x==1u?0.0:1.0);
        return;
    }
    ivec2 texelPosition=resolvePosition();
    vec4 texColor=textureMode==0u ? vec4(1,1,1,2) :
        fetchModelTexel(texelPosition);
    if (textureMode!=0u && (passMode.w & 1u)!=0u && model!=0u && polygon!=0u) {
        // Model-only filtering. SPRT also carries field/background tiles: changing
        // their native sample breaks exact HD reference matching and reveals
        // tile rectangles. Bit4 intentionally does not enable that unsafe path.
        vec2 pos=rawUV-vec2(0.5);
        ivec2 lo=ivec2(uvBounds.xy),hi=ivec2(uvBounds.zw);
        ivec2 origin=ivec2(floor(pos));vec2 weight=fract(pos);
        vec4 a=fetchModelTexel(clamp(origin,lo,hi));
        vec4 b=fetchModelTexel(clamp(origin+ivec2(1,0),lo,hi));
        vec4 c=fetchModelTexel(clamp(origin+ivec2(0,1),lo,hi));
        vec4 d=fetchModelTexel(clamp(origin+ivec2(1,1),lo,hi));
        // Never mix transparency or different PS1 blend/mask classes. Keep
        // authored cutouts and neighbouring atlas regions from bleeding.
        if (a!=vec4(0) && b!=vec4(0) && c!=vec4(0) && d!=vec4(0) &&
            a.a==b.a && a.a==c.a && a.a==d.a)
            texColor=mix(mix(a,b,weight.x),mix(c,d,weight.x),weight.y);
    }
    // An unmarked alpha-authored room atlas may refine an opaque cutout in
    // the scaled presentation, inside the native silhouette. Reference RGB
    // cannot distinguish transparent zero from opaque black (0x8000). Never
    // let a matching black reference resurrect a transparent palette texel:
    // doing so can expose rectangular foreground packet bounds. Native VRAM,
    // mask writes and all PS1 semi-transparent primitives stay unchanged.
    // Opaque draws use ONE / ONE_MINUS_SRC_ALPHA, so output premultiplied RGB.
    // Mode7 is an explicit, static-only authored silhouette paired with a
    // coherent underlay. Its alpha can cross the native staircase. Mode6
    // and all unmarked packs retain the strict native-transparent guard.
    // Full-coverage HD texture page (opt-in mode 8): the material is already
    // authored for the current CLUT row (page windows select it), and its own
    // alpha owns the glyph silhouette. This lets a redesigned HUD atlas draw
    // clean antialiased glyphs past the native 4bpp pixel mask. Semi-trans
    // primitives fall back to the native path below so PS1 ABR still applies.
    bool isSemiTrans = vertexColor.a < 0.75;
    if (passMode.y>1u && passMode.x==0u && hdUV.z>7.5 && hdUV.z<8.5 &&
        textureMode!=0u && !isSemiTrans) {
        vec4 material=texture(texHD,hdUV.xy);
        if (material.a<=0.0) discard;
        vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
        FragColor=vec4(clamp(material.rgb*tint,0.0,1.0),material.a);
        return;
    }
    bool staticHdCoverage=hdUV.z>6.5 && hdUV.z<7.5;
    bool staticPaletteMatches=true;
    if (passMode.y>1u && passMode.x==0u && hdUV.z>5.5 && hdUV.z<7.5 &&
        textureMode!=0u && (staticHdCoverage || texColor!=vec4(0)) && vertexColor.a>=0.75) {
        ivec2 size=textureSize(texHD,0);
        ivec2 reference=referencePixel(atlasTexel(texelPosition));
        vec3 basis=texelFetch(texHD,reference,0).rgb;
        if (all(equal(floor(basis*31.0+0.5),floor(texColor.rgb*31.0+0.5)))) {
            if (staticHdCoverage && all(equal(floor(basis*31.0+0.5),vec3(0)))) {
                // Transparent black matches an unchanged hole as well as a
                // cleared palette. Require a live colored reference texel.
                int witness=int(floor(texelFetch(texHD,reference,0).a*255.0+0.5));
                ivec2 at=ivec2(witness%16,witness/16);
                vec2 pixel=hdUV.xy*vec2(size);
                ivec2 cell=ivec2(floor(pixel/68.0))*68;
                vec2 local=(pixel-vec2(cell)-vec2(2))/4.0;
                vec4 nativeWitness=fetchModelTexel(ivec2(round(rawUV-local))+at);
                vec3 originalWitness=texelFetch(texHD,cell+ivec2(4)+at*4+ivec2(0,size.y/2),0).rgb;
                vec3 original5=floor(originalWitness*31.0+0.5);
                staticPaletteMatches=nativeWitness!=vec4(0) && any(notEqual(original5,vec3(0))) &&
                    all(equal(original5,floor(nativeWitness.rgb*31.0+0.5)));
            }
            if (staticPaletteMatches) {
                vec4 material=texture(texHD,staticHdCoverage ? hdUV.xy : materialUV(atlasTexel(texelPosition)));
                if (material.a<=0.0) discard;
                vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
                FragColor=vec4(clamp(material.rgb*tint,0.0,1.0)*material.a,material.a);
                return;
            }
        }
    }
    // check for full transparency
    if (texColor == vec4(0, 0, 0, 0)) {
        if (passMode.x != 0u) discard;
        FragColor = vec4(0);
        return;
    }
    if (passMode.x == 1u) {
        FragColor = vec4(0,0,0,textureMode == 0u ? 0.0 : texColor.a);
        return;
    }
    // when a color has the 0x8000 bit left then it has the semitrans flag on
    bool colorSemiTrans = texColor.a > 0;
    // PS1-accurate texture-color modulation: (tex5 * col8) >> 7, clamp to 31
    vec3 modColor;
    if (textureMode == 0u) {
        // untextured: PS1 uses color directly, no modulation
        vec3 color = nativeAffineAttributes() ? nativeColorValue() / 255.0 : vertexColor.rgb;
        modColor = texColor.rgb * (color + attributeRoundingBias() / 255.0);
    } else {
        vec3 tex5 = floor(texColor.rgb * 31.0 + 0.5);
        vec3 color8 = nativeAffineAttributes() ? nativeColorValue() : vertexColor.rgb * 127.5;
        vec3 col8 = min(floor(color8 +
                             (polygon != 0u ? attributeRoundingBias() : 0.5)), vec3(255.0));
        vec3 prod8 = min(tex5 * col8 / 16.0, vec3(255.0));
        modColor = dither != 0u ? prod8 / 255.0
                                : floor(prod8 / 8.0) / 31.0;
    }
    if ((passMode.w & 2u) != 0u && textureMode != 0u)
        modColor = texColor.rgb * vertexColor.rgb;
    modColor = applyDither(modColor);
    bool enhancedPixel=false;
    // Presentation only. The original texel still owns coverage, STP and
    // palette changes. Unmatched reference colours fall back pixel by pixel.
    if (passMode.y>1u && ((hdUV.z>0.5 && hdUV.z<1.5) ||
                         (hdUV.z>5.5 && hdUV.z<7.5)) && textureMode!=0u && staticPaletteMatches) {
        ivec2 reference=referencePixel(atlasTexel(texelPosition));
        vec3 basis=texelFetch(texHD,reference,0).rgb;
        if (all(equal(floor(basis*31.0+0.5),floor(texColor.rgb*31.0+0.5)))) {
            vec3 enhanced=texture(texHD,materialUV(atlasTexel(texelPosition))).rgb;
            vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
            modColor=clamp(enhanced*tint,0.0,1.0);
            enhancedPixel=true;
        }
    }
    // Matched opaque room texels keep full native coverage. Room layers are
    // complementary cutouts: the transparent hole under a foreground is
    // exactly the foreground's opaque mask, with nothing drawn beneath it.
    // Fading coverage inside either silhouette therefore blends both layers
    // towards that empty hole and leaves a dark staircase along every shared
    // edge (issue #208). Reviewed mattes and underlays refine edges instead.
    // Exact source-page/CLUT matching owns identity; native texel still owns
    // transparent cutouts, STP, mask writes and blend classification.
    if (passMode.y>1u && hdUV.z>4.5 && hdUV.z<5.5 && polygon!=0u && textureMode!=0u) {
        vec3 enhanced=texture(texHD,hdUV.xy).rgb;
        vec3 tint=min(floor(vertexColor.rgb*127.5+0.5),vec3(255.0))/128.0;
        modColor=clamp(enhanced*tint,0.0,1.0);enhancedPixel=true;
    }
    if (passMode.x == 2u && (enhancedPixel || (passMode.w & 2u) != 0u)) {
        if (colorSemiTrans && isSemiTrans) {
            vec3 back = texelFetch(texBlend, ivec2(gl_FragCoord.xy), 0).rgb;
            uint abr = (tpage & 0x60u) >> 5u;
            if (abr == 0u) modColor = (back + modColor) * 0.5;
            else if (abr == 1u) modColor = back + modColor;
            else if (abr == 2u) modColor = back - modColor;
            else modColor = back + modColor * 0.25;
        }
        FragColor = vec4(clamp(modColor, 0.0, 1.0), textureMode == 0u ? 0.0 : texColor.a);
        return;
    }
    if (passMode.x == 2u) {
        ivec3 color = ivec3(floor(modColor * 31.0 + 0.5));
        if (colorSemiTrans && isSemiTrans) {
            ivec3 back = ivec3(floor(texelFetch(texBlend,
                ivec2(gl_FragCoord.xy), 0).rgb * 31.0 + 0.5));
            uint abr = (tpage & 0x60u) >> 5u;
            if (abr == 0u) color = (back + color) >> 1;
            else if (abr == 1u) color = back + color;
            else if (abr == 2u) color = back - color;
            else color = back + (color >> 2);
        }
        FragColor = vec4(vec3(clamp(color,ivec3(0),ivec3(31))) / 31.0,
                         textureMode == 0u ? 0.0 : texColor.a);
        return;
    }
    // pre-multiplied alpha output for ONE, ONE_MINUS_SRC_ALPHA blending
    if (colorSemiTrans && isSemiTrans) {
        uint abr = (tpage & 0x60u) >> 5u;
        if (abr == 0u) {
            FragColor = vec4(modColor * 0.5, 0.5); // 50% blend
        } else if (abr == 1u) {
            FragColor = vec4(modColor, 0.0); // additive
        } else if (abr == 2u) {
            FragColor = vec4(modColor, 0.0); // subtractive
        } else {                                  // abr == 3u
            FragColor = vec4(modColor * 0.25, 0.0); // B + F/4
        }
    } else {
        FragColor = vec4(modColor, 1.0); // full opacity
    }
}
