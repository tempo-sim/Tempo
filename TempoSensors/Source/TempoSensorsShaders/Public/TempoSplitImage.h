// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "Containers/StaticArray.h"
#include "CoreMinimal.h"
#include "RenderGraphFwd.h"
#include "RHIDefinitions.h"

enum class ETempoEncodedImageKind : uint8
{
	// Alpha 255.
	Color,
	// 24 bits, linear in depth, the least significant byte in R and the most in B.
	Depth,
	// One byte, in R.
	Label,
};

struct FTempoSplitImageParameters
{
	static constexpr uint32 NotWritten = MAX_uint32;

	// Whether the input packs a depth, in 16-bit channels, as well as color and label.
	bool bInputHasDepth = false;
	// Whether color is written B, G, R in memory order, rather than R, G, B.
	bool bColorIsBGR = false;
	// Where in the output each image goes, in bytes, a multiple of 4. Each needs room for its pixels
	// rounded up to a multiple of 4: 3 bytes each for color, 1 for labels, and 4 for depth or an encoded image.
	uint32 ColorOffset = NotWritten;
	uint32 LabelOffset = NotWritten;
	uint32 DepthOffset = NotWritten;
	uint32 EncodedOffset = NotWritten;
	// The input's largest depth code, and the depths at that code and at 0, in any one unit whose
	// multiple MetersPerUnit is.
	uint32 MaxDepthCode = 0;
	float MinDepth = 0.0f;
	float MaxDepth = 0.0f;
	float MetersPerUnit = 0.01f;
	// What to write at EncodedOffset.
	ETempoEncodedImageKind EncodedKind = ETempoEncodedImageKind::Color;
	// For an encoded depth: that of the largest 24-bit value.
	float EncodedDepthRangeMeters = 1000.0f;
	// For encoded labels: the byte to write for each.
	TStaticArray<uint8, 256> EncodedLabelMap = TStaticArray<uint8, 256>(InPlace, 0);
};

// Writes the images packed in a camera's final target, Input, to Output, a byte address buffer's.
TEMPOSENSORSSHADERS_API void AddTempoSplitImagePass(
	FRDGBuilder& GraphBuilder,
	ERHIFeatureLevel::Type FeatureLevel,
	FRDGTextureRef Input,
	const FTempoSplitImageParameters& Parameters,
	FRDGBufferUAVRef Output);
