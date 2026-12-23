// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#ifndef FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0 // Reference
#endif

FfxFloat32x4 WrapHistory(FfxInt32x2 iPxSample)
{
    return LoadHistory(iPxSample);
}

DeclareCustomFetchBicubicSamples(FetchHistorySamples, WrapHistory)
DeclareCustomTextureSample(HistorySample, FFX_FSR3UPSCALER_GET_LANCZOS_SAMPLER1D(FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE), FetchHistorySamples)

#if FFX_HALF
FFX_MIN16_F4 WrapHistory16(FfxInt32x2 iPxSample)
{
    return FFX_MIN16_F4(LoadHistory(iPxSample));
}

DeclareCustomFetchBicubicSamplesMin16(FetchHistorySamples16, WrapHistory16)
DeclareCustomTextureSampleMin16(HistorySample16, FFX_FSR3UPSCALER_GET_LANCZOS_SAMPLER1D(FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE), FetchHistorySamples16)
#endif

FfxFloat32x2 GetMotionVector(FfxInt32x2 iPxHrPos, FfxFloat32x2 fHrUv)
{
#if FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS
    const FfxFloat32x2 fDilatedMotionVector = LoadDilatedMotionVector(FFX_MIN16_I2(fHrUv * RenderSize()));
#else
    const FfxFloat32x2 fDilatedMotionVector = LoadInputMotionVector(iPxHrPos);
#endif

    return fDilatedMotionVector;
}

void ComputeReprojectedUVs(FFX_PARAMETER_INOUT AccumulationPassCommonParams params)
{
    params.fReprojectedHrUv = params.fHrUv + params.fMotionVector;

    params.bIsExistingSample = IsUvInside(params.fReprojectedHrUv);
}

FfxFloat32x4 SampleHistoryCatmullRom5(FfxFloat32x2 p, FfxInt32x2 texSize)
{
    const FfxFloat32x2 texelSize = FfxFloat32x2(1.0f, 1.0f) / FfxFloat32x2(texSize);
    const FfxFloat32x2 samplePos = p * FfxFloat32x2(texSize);
    const FfxFloat32x2 texPos1   = floor(samplePos - 0.5f) + 0.5f;
    const FfxFloat32x2 f         = samplePos - texPos1;

    const FfxFloat32x2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    const FfxFloat32x2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    const FfxFloat32x2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    const FfxFloat32x2 w3 = f * f * (-0.5f + 0.5f * f);

    const FfxFloat32x2 w12      = w1 + w2;
    const FfxFloat32x2 offset12 = w2 / max(w12, FfxFloat32x2(1e-5f, 1e-5f));

    const FfxFloat32x2 texPos0  = (texPos1 - 1.0f) * texelSize;
    const FfxFloat32x2 texPos3  = (texPos1 + 2.0f) * texelSize;
    const FfxFloat32x2 texPos12 = (texPos1 + offset12) * texelSize;

    FfxFloat32x4 result = FfxFloat32x4(0.0f, 0.0f, 0.0f, 0.0f);
    result += SampleHistory(FfxFloat32x2(texPos12.x, texPos0.y))  * (w12.x * w0.y);
    result += SampleHistory(FfxFloat32x2(texPos0.x,  texPos12.y)) * (w0.x  * w12.y);
    result += SampleHistory(FfxFloat32x2(texPos12.x, texPos12.y)) * (w12.x * w12.y);
    result += SampleHistory(FfxFloat32x2(texPos3.x,  texPos12.y)) * (w3.x  * w12.y);
    result += SampleHistory(FfxFloat32x2(texPos12.x, texPos3.y))  * (w12.x * w3.y);
    const FfxFloat32 weights = w12.x * (w0.y + w12.y + w3.y) + w12.y * (w0.x + w3.x);
    return max(result / max(weights, 1e-5f), FfxFloat32x4(0.0f, 0.0f, 0.0f, 0.0f));
}

void ReprojectHistoryColor(const AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)

{
    const FfxFloat32x4 fReprojectedHistory = SampleHistoryCatmullRom5(params.fReprojectedHrUv, PreviousFrameUpscaleSize());

    data.fHistoryColor = fReprojectedHistory.rgb;
    data.fHistoryColor *= DeltaPreExposure();
    data.fHistoryColor *= Exposure();

    data.fHistoryColor = RGBToYCoCg(data.fHistoryColor);

    data.fLock = fReprojectedHistory.w;
}
