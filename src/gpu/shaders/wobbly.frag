// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vTexCoord;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform WobblyParams {
    vec4 ctrlX[4];
    vec4 ctrlY[4];
    vec4 outputSizePx;
    vec4 srcUv;
    ivec4 flags;
};

layout(binding = 1) uniform sampler2D uTexture;

void main()
{
    float mask = outputSizePx.w;
    if (mask <= 0.0) {
        discard;
    }
    vec4 c = texture(uTexture, vTexCoord);
    c = ((flags.y & 2) != 0) ? c.bgra : c;
    c.a = ((flags.y & 1) != 0) ? 1.0 : c.a;
    fragColor = c * mask;
}
