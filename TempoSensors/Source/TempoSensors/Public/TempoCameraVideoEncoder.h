// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoSensors/Camera.pb.h"

#include "CoreMinimal.h"
#include "Templates/UniquePtr.h"

class UTextureRenderTarget2D;

// One encoded H.264 frame, with the metadata needed to fill out a TempoSensors::VideoFrame proto.
struct FTempoEncodedVideoPacket
{
	TArray<uint8> Data;
	uint32 Width = 0;
	uint32 Height = 0;
	bool bIsKeyframe = false;
	double CaptureTime = 0.0;
	int32 SequenceId = 0;
};

// Wraps an AVCodecs H.264 encoder running against an Unreal RHI texture target. Lifecycle:
//   1. Configure(...) opens (or reconfigures) the encoder for a given size/codec/bitrate/KFI/profile.
//   2. EncodeRenderTarget_RenderThread(...) is called from the camera's render-thread hook with the
//      camera's final texture target. Forces an IDR every KeyframeInterval frames.
//   3. DequeuePacket(...) is called from the game thread to take encoded packets out, oldest first.
//   4. Close() tears the encoder down (e.g. when no streamers are subscribed for a while).
//
// Lossy and not bit-deterministic across runs — the shared instance broadcasts the same encoded
// bytes to every pending VideoRequest, so late-joining clients have to wait for the next IDR.
class TEMPOSENSORS_API FTempoCameraVideoEncoder
{
public:
	FTempoCameraVideoEncoder();
	~FTempoCameraVideoEncoder();

	// Resolution + parameter set. Reopening with different values closes the old encoder cleanly
	// and forces an IDR on the next encoded frame.
	struct FConfig
	{
		uint32 Width = 0;
		uint32 Height = 0;
		uint32 TargetFramerate = 30;
		uint32 BitrateKbps = 8000;
		uint32 KeyframeInterval = 30;
		TempoSensors::VideoCodec Codec = TempoSensors::VideoCodec::H264;
		TempoSensors::H264Profile H264Profile = TempoSensors::H264Profile::H264_MAIN;
	};

	// Open or reconfigure the encoder. Cheap when NewConfig matches the currently-applied config.
	// Returns false if it is not open: it could not open, or it failed and has not been rearmed.
	// RequestGeneration is the generation (from OnRequest) of the request NewConfig came from: an
	// open that fails reports that generation, so only requests up to it are failed.
	bool Configure(const FConfig& NewConfig, uint64 RequestGeneration);

	bool IsOpen() const;

	void Close();

	// Render-thread entry point. Wraps the texture target's RHI texture in an FVideoResourceRHI
	// and submits it to the encoder. Forces an IDR if FrameCount is divisible by KeyframeInterval.
	// CaptureTime/SequenceId are stamped onto each packet drained for this frame.
	void EncodeRenderTarget_RenderThread(UTextureRenderTarget2D* RenderTarget, double CaptureTime, int32 SequenceId);

	// Render-thread entry point for a render frame without a new capture. Sends the captures that are
	// waiting for their copies to complete, and takes the frames the encoder has finished since, so a
	// capture is not held until the next one.
	void SendCompletedCaptures_RenderThread();

	// Game-thread. Takes the oldest completed packet, leaving the rest queued. False when there is none.
	bool DequeuePacket(FTempoEncodedVideoPacket& OutPacket);

	// Game-thread drain. Moves all completed packets out of the internal queue.
	void DrainPackets(TArray<FTempoEncodedVideoPacket>& OutPackets);

	// Why the encoder could not open or initialise.
	enum class EErrorKind : uint8
	{
		// The request asked for a codec this encoder does not implement.
		UnsupportedCodec,
		// This device has no hardware encoder, or no codec plugin could create one.
		NoEncoder,
		// The encoder was created but did not initialise on its first frames.
		InitFailed,
	};

	struct FError
	{
		EErrorKind Kind = EErrorKind::InitFailed;
		FString Message;
		// The generation of the request whose config the failing open was made from. A request with
		// a later generation arrived after that open began, so the failure is not its own.
		uint64 Generation = 0;
	};

	// Game thread, on each new video request; returns the request's generation. A failure already
	// reported (taken) is cleared, so the new request gets an attempt of its own; one not yet
	// reported is left for the requests it belongs to, and is not retried in the meantime.
	uint64 OnRequest();

	// Game thread. True, once per failure, with the failure not yet taken. The caller fails its
	// pending requests whose generation is at most the error's, and calls Rearm() if any remain.
	bool TakeError(FError& OutError);

	// Game thread. After a failure Configure does not reopen the encoder until a new request
	// arrives; Rearm lets it reopen for pending requests the failure did not belong to.
	void Rearm();

private:
	// pImpl. Keeps AVCodecs types (FVideoEncoder, FVideoResourceRHI, FAVDevice, packet queue,
	// applied config) out of the public header so consumers don't need AVCodecs on their include
	// path.
	struct FImpl;
	TUniquePtr<FImpl> Impl;
};
