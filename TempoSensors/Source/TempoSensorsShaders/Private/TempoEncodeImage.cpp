// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoEncodeImage.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

namespace
{
	// GTempoCamera_Max_Depth_Code, which is in a module that depends on this one.
	constexpr uint32 ShaderMaxDepthCode = (1u << 22) - 1u;
}

class FTempoEncodeImageCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FTempoEncodeImageCS);
	SHADER_USE_PARAMETER_STRUCT(FTempoEncodeImageCS, FGlobalShader);

	static constexpr int32 ThreadGroupSize = 8;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, InputTexture)
		SHADER_PARAMETER(FUintVector2, InputSize)
		SHADER_PARAMETER(uint32, bInputHasDepth)
		SHADER_PARAMETER(uint32, ImageKind)
		SHADER_PARAMETER(uint32, OutputOffset)
		SHADER_PARAMETER(float, DepthLog2Scale)
		SHADER_PARAMETER(float, DepthLog2PerCode)
		SHADER_PARAMETER_ARRAY(FUintVector4, LabelMap, [16])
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
		OutEnvironment.SetDefine(TEXT("MAX_DEPTH_CODE"), ShaderMaxDepthCode);
		OutEnvironment.SetDefine(TEXT("KIND_COLOR"), static_cast<uint32>(ETempoEncodeImageKind::Color));
		OutEnvironment.SetDefine(TEXT("KIND_DEPTH"), static_cast<uint32>(ETempoEncodeImageKind::Depth));
	}
};

IMPLEMENT_GLOBAL_SHADER(FTempoEncodeImageCS, "/Plugin/TempoSensors/Private/TempoEncodeImage.usf", "MainCS", SF_Compute);

void AddTempoEncodeImagePass(
	FRDGBuilder& GraphBuilder,
	ERHIFeatureLevel::Type FeatureLevel,
	FRDGTextureRef Input,
	const FTempoEncodeImageParameters& Parameters,
	FRDGBufferUAVRef Output)
{
	check(Input && Output);
	const FIntPoint Size = Input->Desc.Extent;

	FTempoEncodeImageCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FTempoEncodeImageCS::FParameters>();
	PassParameters->InputTexture = Input;
	PassParameters->InputSize = FUintVector2(Size.X, Size.Y);
	PassParameters->bInputHasDepth = Parameters.bInputHasDepth;
	PassParameters->ImageKind = static_cast<uint32>(Parameters.Kind);
	PassParameters->OutputOffset = Parameters.OutputOffset;
	if (Parameters.Kind == ETempoEncodeImageKind::Depth)
	{
		check(Parameters.bInputHasDepth && Parameters.MaxDepthCode == ShaderMaxDepthCode);
		PassParameters->DepthLog2Scale = static_cast<float>(FMath::Log2(static_cast<double>(Parameters.MaxDepth) / Parameters.DepthRange));
		PassParameters->DepthLog2PerCode = static_cast<float>(FMath::Log2(static_cast<double>(Parameters.MinDepth) / Parameters.MaxDepth) / Parameters.MaxDepthCode);
	}
	for (int32 Index = 0; Index < 16; ++Index)
	{
		uint32 Words[4];
		FMemory::Memcpy(Words, &Parameters.LabelMap[Index * 16], sizeof(Words));
		PassParameters->LabelMap[Index] = FUintVector4(Words[0], Words[1], Words[2], Words[3]);
	}
	PassParameters->Output = Output;

	const TShaderMapRef<FTempoEncodeImageCS> ComputeShader(GetGlobalShaderMap(FeatureLevel));
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("TempoEncodeImage %dx%d", Size.X, Size.Y),
		ComputeShader,
		PassParameters,
		FComputeShaderUtils::GetGroupCount(Size, FTempoEncodeImageCS::ThreadGroupSize));
}
