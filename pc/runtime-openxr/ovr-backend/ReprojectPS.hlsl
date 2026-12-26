// MIT License
//
// Copyright(c) 2025-2026 Matthieu Bucchianeri
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "constantsbuffer.h"
#include "utils.hlsli"

cbuffer cb : register(b0)
{
    ConstantsBuffer cb;
};

SamplerState linearSampler : register(s0);

Texture2D<float4> sourceColor : register(t0);

float4 main(in float4 position : SV_Position, in float3 reprojectedCoord : TEXCOORD0) : SV_Target
{
    float2 reprojectedNdc = reprojectedCoord.xy / reprojectedCoord.z;
    float2 texCoord = NdcToTexCoord(reprojectedNdc);
    float2 realTexCoord = ApplyImageRect(texCoord, cb.imageRectNormalized, cb.flipY);

    // RinCast: how many of the game's pixels this one covers, taken before the discard below so
    // the derivatives stay defined. Games usually render larger than the stream; one sample per
    // pixel would skip most of theirs and fine detail would shimmer. Shrinking, average the ones
    // covered instead, from a 4x4 grid of bilinear samples.
    float w, h;
    sourceColor.GetDimensions(w, h);
    const float2 covered = float2(length(ddx(realTexCoord) * float2(w, h)), length(ddy(realTexCoord) * float2(w, h)));

    if (any(abs(reprojectedNdc) > 1.0))
    {
        discard;
    }

    float4 color;
    if (covered.x <= 1.05 && covered.y <= 1.05)
    {
        color = sourceColor.SampleLevel(linearSampler, realTexCoord, 0);
    }
    else
    {
        const float2 step = max(covered, 1.0) / (4.0 * float2(w, h));
        color = 0;
        [unroll] for (int y = 0; y < 4; y++)
            [unroll] for (int x = 0; x < 4; x++)
                color += sourceColor.SampleLevel(linearSampler, realTexCoord + (float2(x, y) - 1.5) * step, 0);
        color /= 16;
    }

    return PreMultiplyAlpha(color);
}
