// MSAA (render_msaa.cpp): the shader that copies one sample per pixel back into the game's G-buffer.
//
// With multisampled rasterization a triangle that covers a sample but not the pixel's centre is shaded with values
// extrapolated to the centre, outside the triangle. On ground seen edge-on that can lie behind the camera: the game's
// logarithmic depth is then the logarithm of a negative number and ends up as 0 (and the velocity can be infinite). Lit, such a
// pixel is not a number, and the motion blur draws it as a black line. A sample like that is never copied: another
// sample of the pixel is taken, or one of a neighbour.
#pragma once
#include <string>

namespace aa {

// n: colour attachments. Uniforms: u_depth, u_c0.., u_sample (the one wanted), u_samples (how many there are).
inline std::string msaa_copy_source(int n)
{
    std::string s = "#version 330\nuniform sampler2DMS u_depth;\nuniform int u_sample;\nuniform int u_samples;\n";
    std::string tests, copies;
    for (int i = 0; i < n; ++i) {
        const std::string k = std::to_string(i);
        s += "uniform sampler2DMS u_c" + k + ";\nlayout(location = " + k + ") out vec4 o_" + k + ";\n";
        tests += "    v = texelFetch(u_c" + k + ", p, s);\n    if (any(isnan(v)) || any(isinf(v))) return false;\n";
        copies += "    o_" + k + " = tidy(texelFetch(u_c" + k + ", q, s));\n";
    }
    // (the near plane, 2.5 cm, is at 4.7e-5)
    s += "const float kNearest = 1e-5;\n"
         "bool sound(ivec2 p, int s)\n{\n"
         "    if (!(texelFetch(u_depth, p, s).r > kNearest)) return false;\n"
         "    vec4 v;\n" + tests +
         "    return true;\n}\n"
         "vec4 tidy(vec4 v)\n{\n"
         "    for (int k = 0; k < 4; ++k) if (isnan(v[k]) || isinf(v[k])) v[k] = 0.0;\n"
         "    return v;\n}\n"
         "void main()\n{\n"
         "    ivec2 p = ivec2(gl_FragCoord.xy), q = p, last = textureSize(u_depth) - 1;\n"
         "    int s = u_sample;\n"
         "    bool found = sound(p, s);\n"
         "    for (int i = 0; i < 9 && !found; ++i) {\n"
         "        ivec2 at = clamp(p + (i == 0 ? ivec2(0) : ivec2((i - 1 + i / 5) % 3, (i - 1 + i / 5) / 3) - 1), ivec2(0), last);\n"
         "        for (int k = 0; k < u_samples && !found; ++k)\n"
         "            if (sound(at, (u_sample + k) % u_samples)) found = true, q = at, s = (u_sample + k) % u_samples;\n"
         "    }\n" + copies +
         "    gl_FragDepth = max(texelFetch(u_depth, q, s).r, kNearest);\n}\n";
    return s;
}

} // namespace aa
