// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSplitImage.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

class FTempoSplitImageCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FTempoSplitImageCS);
	SHADER_USE_PARAMETER_STRUCT(FTempoSplitImageCS, FGlobalShader);

	static constexpr int32 ThreadGroupSize = 64;
	// GTempoCamera_Max_Depth_Code, which is in a module that depends on this one.
	static constexpr uint32 MaxDepthCode = (1u << 22) - 1u;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, InputTexture)
		SHADER_PARAMETER(FUintVector2, InputSize)
		SHADER_PARAMETER(uint32, bInputHasDepth)
		SHADER_PARAMETER(uint32, bColorIsBGR)
		SHADER_PARAMETER(uint32, ColorOffset)
		SHADER_PARAMETER(uint32, LabelOffset)
		SHADER_PARAMETER(uint32, DepthOffset)
		SHADER_PARAMETER(uint32, EncodedOffset)
		SHADER_PARAMETER(float, MaxDepthMeters)
		SHADER_PARAMETER(float, DepthLog2PerCode)
		SHADER_PARAMETER(uint32, EncodedKind)
		SHADER_PARAMETER(float, EncodedDepthRangeMeters)
		SHADER_PARAMETER_ARRAY(FUintVector4, EncodedLabelMap, [16])
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, Output)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), ThreadGroupSize);
		OutEnvironment.SetDefine(TEXT("MAX_DEPTH_CODE"), MaxDepthCode);
		OutEnvironment.SetDefine(TEXT("ENCODED_COLOR"), static_cast<uint32>(ETempoEncodedImageKind::Color));
		OutEnvironment.SetDefine(TEXT("ENCODED_DEPTH"), static_cast<uint32>(ETempoEncodedImageKind::Depth));
	}
};

IMPLEMENT_GLOBAL_SHADER(FTempoSplitImageCS, "/Plugin/TempoSensors/Private/TempoSplitImage.usf", "MainCS", SF_Compute);

void AddTempoSplitImagePass(
	FRDGBuilder& GraphBuilder,
	ERHIFeatureLevel::Type FeatureLevel,
	FRDGTextureRef Input,
	const FTempoSplitImageParameters& Parameters,
	FRDGBufferUAVRef Output)
{
	check(Input && Output);
	const FIntPoint Size = Input->Desc.Extent;

	FTempoSplitImageCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FTempoSplitImageCS::FParameters>();
	PassParameters->InputTexture = Input;
	PassParameters->InputSize = FUintVector2(Size.X, Size.Y);
	PassParameters->bInputHasDepth = Parameters.bInputHasDepth;
	PassParameters->bColorIsBGR = Parameters.bColorIsBGR;
	PassParameters->ColorOffset = Parameters.ColorOffset;
	PassParameters->LabelOffset = Parameters.LabelOffset;
	PassParameters->DepthOffset = Parameters.DepthOffset;
	PassParameters->EncodedOffset = Parameters.EncodedOffset;
	PassParameters->EncodedKind = static_cast<uint32>(Parameters.EncodedKind);
	PassParameters->EncodedDepthRangeMeters = Parameters.EncodedDepthRangeMeters;
	for (int32 Index = 0; Index < 16; ++Index)
	{
		uint32 Words[4];
		FMemory::Memcpy(Words, &Parameters.EncodedLabelMap[Index * 16], sizeof(Words));
		PassParameters->EncodedLabelMap[Index] = FUintVector4(Words[0], Words[1], Words[2], Words[3]);
	}
	const bool bEncodesDepth = Parameters.EncodedOffset != FTempoSplitImageParameters::NotWritten && Parameters.EncodedKind == ETempoEncodedImageKind::Depth;
	if (Parameters.DepthOffset != FTempoSplitImageParameters::NotWritten || bEncodesDepth)
	{
		check(Parameters.bInputHasDepth && Parameters.MaxDepthCode == FTempoSplitImageCS::MaxDepthCode);
		PassParameters->MaxDepthMeters = Parameters.MaxDepth * Parameters.MetersPerUnit;
		PassParameters->DepthLog2PerCode = static_cast<float>(FMath::Log2(static_cast<double>(Parameters.MinDepth) / Parameters.MaxDepth) / Parameters.MaxDepthCode);
	}
	PassParameters->Output = Output;

	const TShaderMapRef<FTempoSplitImageCS> ComputeShader(GetGlobalShaderMap(FeatureLevel));
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("TempoSplitImage %dx%d", Size.X, Size.Y),
		ComputeShader,
		PassParameters,
		FComputeShaderUtils::GetGroupCountWrapped(FMath::DivideAndRoundUp(Size.X * Size.Y, 4), FTempoSplitImageCS::ThreadGroupSize));
}
