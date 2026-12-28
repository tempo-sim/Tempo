// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "Containers/StaticArray.h"
#include "CoreMinimal.h"
#include "RenderGraphFwd.h"
#include "RHIDefinitions.h"

enum class ETempoEncodeImageKind : uint32
{
	Color,
	Depth,
	Label,
};

struct FTempoEncodeImageParameters
{
	ETempoEncodeImageKind Kind = ETempoEncodeImageKind::Color;
	// Whether the input packs a depth, in 16-bit channels, as well as color and label.
	bool bInputHasDepth = false;
	// The input's largest depth code, and the depths, in any one unit, at that code and at 0.
	uint32 MaxDepthCode = 0;
	float MinDepth = 0.0f;
	float MaxDepth = 0.0f;
	// The depth, in the same unit, of the largest of the 24-bit values written.
	float DepthRange = 0.0f;
	TStaticArray<uint8, 256> LabelMap = TStaticArray<uint8, 256>(InPlace, 0);
	// Where in the output buffer the image goes.
	uint32 OutputOffset = 0;
};

// Writes one of the images packed in a camera's final target, Input, to Output, a byte address buffer: four
// bytes per pixel in FColor's order, rows tightly packed.
TEMPOSENSORSSHADERS_API void AddTempoEncodeImagePass(
	FRDGBuilder& GraphBuilder,
	ERHIFeatureLevel::Type FeatureLevel,
	FRDGTextureRef Input,
	const FTempoEncodeImageParameters& Parameters,
	FRDGBufferUAVRef Output);
