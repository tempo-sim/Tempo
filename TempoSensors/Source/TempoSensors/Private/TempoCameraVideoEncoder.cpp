// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCameraVideoEncoder.h"

#include "TempoSensors.h"

#include "AVDevice.h"
#include "AVResult.h"
#include "Video/VideoEncoder.h"
#include "Video/VideoPacket.h"
#include "Video/Encoders/Configs/VideoEncoderConfigH264.h"
#include "Video/CodecUtils/CodecUtilsH264.h"
#include "Video/Resources/VideoResourceRHI.h"

#include "Containers/Queue.h"
#include "DynamicRHI.h"
#include "Engine/TextureRenderTarget2D.h"
#include "RHICommandList.h"
#include "RenderingThread.h"
#include "TextureResource.h"

#include <atomic>

namespace
{
	EH264Profile ToAVH264Profile(TempoSensors::H264Profile Profile)
	{
		switch (Profile)
		{
		case TempoSensors::H264Profile::H264_BASELINE:
			return EH264Profile::Baseline;
		case TempoSensors::H264Profile::H264_HIGH:
			return EH264Profile::High;
		case TempoSensors::H264Profile::H264_MAIN:
		default:
			return EH264Profile::Main;
		}
	}

	// Pick a sensible default bitrate when the request asks for 0 (auto). Scales with pixel count
	// at ~0.1 bits/pixel/frame at 30fps — a generic streaming-quality target.
	uint32 DefaultBitrateKbps(uint32 Width, uint32 Height, uint32 Framerate)
	{
		const uint64 Pixels = static_cast<uint64>(Width) * Height;
		const uint64 Bps = static_cast<uint64>(Pixels * Framerate) / 10; // ~0.1 bpp
		return static_cast<uint32>(FMath::Clamp<uint64>(Bps / 1000, 1000, 50000));
	}
}

struct FTempoCameraVideoEncoder::FImpl
{
	// Backing encoder. Holds onto the resource-typed encoder directly so the SendFrame call site
	// doesn't need a static_cast.
	TSharedPtr<TVideoEncoder<FVideoResourceRHI>> Encoder;

	// Hardware device this encoder runs against (cached from FAVDevice::GetHardwareDevice()).
	TSharedPtr<FAVDevice> Device;

	// Staging texture used to feed the encoder on Mac/Linux, where the camera's render target lacks
	// the platform-specific flag the encoder backend needs (CPUReadback for Metal/VideoToolbox,
	// External for Vulkan→CUDA interop). Allocated lazily, reused across frames when the descriptor
	// matches, copied into via CopyFrom each frame.
	TSharedPtr<FVideoResourceRHI> StagingResource;

#if PLATFORM_WINDOWS
	struct FWindowsCaptureSlot
	{
		FTextureRHIRef Texture;
		FGPUFenceRHIRef Fence;
		double CaptureTime = 0.0;
		int32 SequenceId = 0;
		bool bCopyPending = false;
		bool bReady = false;
	};

	// Dedicated shareable textures decouple NVENC from the live camera render target. Their GPU
	// fences are only polled from later render callbacks, so this never blocks the render thread.
	TArray<FWindowsCaptureSlot> WindowsCaptureSlots;
	int32 NextWindowsCaptureSlot = 0;
#endif

#if PLATFORM_LINUX
	enum class ELinuxCaptureSlotState : uint8
	{
		Free,
		// The copy into the slot is recorded; its fence has not completed.
		Copying,
		// The copy has completed; the slot waits to be sent.
		Ready,
		// Sent to the encoder, which has not yet returned its packet.
		Encoding,
	};

	struct FLinuxCaptureSlot
	{
		// Created with the External flag NVCodecs needs to import it into CUDA.
		TSharedPtr<FVideoResourceRHI> Resource;
		FGPUFenceRHIRef Fence;
		double CaptureTime = 0.0;
		int32 SequenceId = 0;
		// Orders captures, so ready slots are sent oldest first.
		uint64 CaptureOrder = 0;
		// The encoder timestamp the slot was sent with, which its packet carries back.
		uint64 EncoderTimestamp = 0;
		ELinuxCaptureSlotState State = ELinuxCaptureSlotState::Free;
	};

	// NVENC reads its input through CUDA, which does not wait for a copy the RHI command list has
	// only recorded, so a resource copied and sent in one callback is encoded with the previous
	// copy's pixels. Each capture is copied into a slot and sent once its GPU fence has completed,
	// stamped with that capture's own time and sequence id. Completed slots are also sent on render
	// frames without a new capture (SendCompletedCaptures_RenderThread), so a capture does not wait
	// for the next one. A slot is not reused until the encoder has returned its packet: CUDA reads
	// it outside the RHI's ordering, so only the packet shows that the encoder is done with it.
	TArray<FLinuxCaptureSlot> LinuxCaptureSlots;
	uint64 NextLinuxCaptureOrder = 0;
	// Captures dropped since the last one that found a free slot, for one warning per stall.
	int32 LinuxDroppedCaptures = 0;

	void ResetLinuxCaptureSlots()
	{
		LinuxCaptureSlots.Reset();
		NextLinuxCaptureOrder = 0;
		LinuxDroppedCaptures = 0;
	}
#endif

	FTempoCameraVideoEncoder::FConfig AppliedConfig;
	bool bConfigured = false;

	// Frame counter used to drive periodic IDRs. Reset to 0 on every Configure() that opens a new
	// encoder, so the very first frame after open is always an IDR.
	uint64 FrameCount = 0;

	// MPSC packet queue: producer is the render thread, consumer is the game thread (SendMeasurements).
	TQueue<FTempoEncodedVideoPacket, EQueueMode::Mpsc> PacketQueue;

	// The bitrate the open encoder was given: the request's, or DefaultBitrateKbps when it asked for 0.
	uint32 AppliedBitrateKbps = 0;

	// How many frames since the last open the backend refused with an error before any succeeded.
	// The encoder is failed only after several, so one transient refusal does not end the streams.
	int32 FirstFrameErrors = 0;

	// Generations order video requests against encoder failures. Each request takes the next one
	// (OnRequest, game thread). An open records the generation of the request its config came from
	// (render thread), and a failure of that open carries it, so the game thread fails only requests
	// that were already pending when the open began.
	std::atomic<uint64> Generation{0};
	uint64 OpenGeneration = 0;

	// The failure not yet taken by the game thread (TakeError), latched on the render thread.
	FCriticalSection ErrorMutex;
	TOptional<FTempoCameraVideoEncoder::FError> PendingError;

	// Set on a failure, under ErrorMutex. While set, Configure does not reopen the encoder, so a
	// failing open is tried and logged once per request, not every render frame. A new request
	// (OnRequest) clears it once the failure has been reported, and Rearm clears it for requests
	// the failure did not belong to.
	std::atomic<bool> bFailed{false};

	void Fail(FTempoCameraVideoEncoder::EErrorKind Kind, const FString& Message)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("FTempoCameraVideoEncoder: %s"), *Message);
		FScopeLock Lock(&ErrorMutex);
		PendingError = FTempoCameraVideoEncoder::FError{ Kind, Message, OpenGeneration };
		bFailed = true;
	}

	// Last source pixel format we logged an "unsupported format" warning for. Lets us emit one
	// warning per format change (e.g. when a depth subscriber arrives and flips the camera RT to
	// PF_A16B16G16R16) instead of spamming the log every frame.
	EPixelFormat LastWarnedUnsupportedFormat = PF_Unknown;

	bool IsOpen() const
	{
		return Encoder.IsValid() && Encoder->IsOpen();
	}

	void CloseEncoder()
	{
		if (Encoder.IsValid())
		{
			Encoder->Close();
			Encoder.Reset();
		}
		StagingResource.Reset();
#if PLATFORM_WINDOWS
		WindowsCaptureSlots.Reset();
		NextWindowsCaptureSlot = 0;
#endif
#if PLATFORM_LINUX
		ResetLinuxCaptureSlots();
#endif
		bConfigured = false;
		FrameCount = 0;
	}

	// Opens the encoder for AppliedConfig. A real failure is reported with its reason (Fail) and
	// returns false. A config with no size yet (the camera's target is not allocated) returns false
	// without one, since a later frame may have a size.
	bool ReopenEncoder()
	{
		if (Encoder.IsValid())
		{
			Encoder->Close();
			Encoder.Reset();
		}
		StagingResource.Reset();
#if PLATFORM_WINDOWS
		WindowsCaptureSlots.Reset();
		NextWindowsCaptureSlot = 0;
#endif
#if PLATFORM_LINUX
		ResetLinuxCaptureSlots();
#endif

		if (AppliedConfig.Width == 0 || AppliedConfig.Height == 0)
		{
			return false;
		}

		if (AppliedConfig.Codec != TempoSensors::VideoCodec::H264)
		{
			Fail(FTempoCameraVideoEncoder::EErrorKind::UnsupportedCodec, TEXT("only the H.264 codec is supported."));
			return false;
		}

		if (!Device.IsValid())
		{
			Device = FAVDevice::GetHardwareDevice();
		}
		if (!Device.IsValid())
		{
			Fail(FTempoCameraVideoEncoder::EErrorKind::NoEncoder,
				TEXT("no AVCodecs hardware device is available, so this machine cannot encode H.264."));
			return false;
		}

		AppliedBitrateKbps = AppliedConfig.BitrateKbps > 0
			? AppliedConfig.BitrateKbps
			: DefaultBitrateKbps(AppliedConfig.Width, AppliedConfig.Height, AppliedConfig.TargetFramerate);
		const uint32 Bitrate = AppliedBitrateKbps * 1000;

		FVideoEncoderConfigH264 Config(EAVPreset::Default);
		Config.Width = AppliedConfig.Width;
		Config.Height = AppliedConfig.Height;
		Config.TargetFramerate = AppliedConfig.TargetFramerate;
		Config.TargetBitrate = static_cast<int32>(Bitrate);
		Config.MaxBitrate = static_cast<int32>(Bitrate * 2);
		Config.RateControlMode = ERateControlMode::CBR;
		Config.LatencyMode = EAVLatencyMode::UltraLowLatency;
		Config.KeyframeInterval = AppliedConfig.KeyframeInterval > 0 ? AppliedConfig.KeyframeInterval : 30;
		Config.Profile = ToAVH264Profile(AppliedConfig.H264Profile);
		// Auto-prepend SPS/PPS to every IDR. Lets a client that joins mid-stream decode from the
		// next keyframe without a separate parameter-set handshake.
		Config.RepeatSPSPPS = true;
		// EH264EntropyCodingMode::Auto maps to a null CFStringRef in the H264→VT config transform,
		// which then crashes inside VTCodecs::SetVTSessionProperty (no null-check before
		// CFStringToString). Pin to CABAC to avoid the crash. Matches what PixelStreaming does.
		Config.EntropyCodingMode = EH264EntropyCodingMode::CABAC;
		Config.AdaptiveTransformMode = EH264AdaptiveTransformMode::Enable;

		Encoder = FVideoEncoder::Create<FVideoResourceRHI>(Device.ToSharedRef(), Config);
		if (!Encoder.IsValid())
		{
			Fail(FTempoCameraVideoEncoder::EErrorKind::NoEncoder,
				TEXT("no H.264 encoder could be created: no vendor codec plugin (NVCodecs/VTCodecs/AMF/WMF) "
					 "is enabled and supported on this device."));
			return false;
		}

		FrameCount = 0;
		FirstFrameErrors = 0;
		return true;
	}

	// Sends Input to the encoder as its next frame, with OutTimestamp the encoder timestamp its packet
	// will carry. False when the encoder refused it; then it may have failed and closed (IsOpen).
	bool SendFrame(const TSharedPtr<FVideoResourceRHI>& Input, uint64& OutTimestamp)
	{
		const uint32 KFI = AppliedConfig.KeyframeInterval > 0 ? AppliedConfig.KeyframeInterval : 30;
		const bool bForceKeyframe = (FrameCount % KFI) == 0;

		const uint32 Timestamp = static_cast<uint32>(FrameCount);
		const FAVResult SendResult = Encoder->SendFrame(Input, Timestamp, bForceKeyframe);
		if (SendResult.IsNotSuccess())
		{
			// Backends may initialise on their first frame (NVENC's nvEncInitializeEncoder runs inside
			// SendFrame), so an encoder that has produced nothing since it opened and keeps refusing
			// frames with an error never opened. Fail it after a few such frames rather than retrying the
			// same initialisation every frame. Only errors count: a pending or warning result (AMF asks for
			// more input while its pipeline fills) is how a working backend starts.
			constexpr int32 MaxFirstFrameErrors = 3;
			if (FrameCount == 0 && (SendResult.IsError() || SendResult.IsFatal())
				&& ++FirstFrameErrors >= MaxFirstFrameErrors)
			{
				Fail(FTempoCameraVideoEncoder::EErrorKind::InitFailed,
					FString::Printf(TEXT("the H.264 encoder did not initialise (%ux%u at %u fps, %u kbps): %s"),
						AppliedConfig.Width, AppliedConfig.Height, AppliedConfig.TargetFramerate,
						AppliedBitrateKbps, *SendResult.Message));
				CloseEncoder();
				return false;
			}
			UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder::SendFrame failed: %s"), *SendResult.Message);
			return false;
		}

		OutTimestamp = Timestamp;
		++FrameCount;
		return true;
	}

	// Takes whatever packets the encoder has finished. NVENC/VT are typically one-in-one-out at low
	// latency, so this usually pulls exactly one packet per frame. When the codec splits one access
	// unit into multiple FVideoPackets (e.g. SPS/PPS + slice NALs on an IDR), the Annex-B bytes are
	// concatenated into OutAggregate so each frame maps 1:1 to a wire VideoFrame. OutTimestamp is the
	// encoder timestamp of the frame they belong to. False when there were none.
	bool ReceivePackets(FTempoEncodedVideoPacket& OutAggregate, uint64& OutTimestamp)
	{
		bool bGotAny = false;
		FVideoPacket RawPacket;
		while (Encoder->ReceivePacket(RawPacket).IsSuccess())
		{
			if (!bGotAny)
			{
				OutTimestamp = RawPacket.Timestamp;
			}
			bGotAny = true;
			OutAggregate.bIsKeyframe |= !!RawPacket.bIsKeyframe;
			if (RawPacket.DataSize > 0 && RawPacket.DataPtr.IsValid())
			{
				OutAggregate.Data.Append(RawPacket.DataPtr.Get(), RawPacket.DataSize);
			}
		}
		if (bGotAny)
		{
			OutAggregate.Width = AppliedConfig.Width;
			OutAggregate.Height = AppliedConfig.Height;
		}
		return bGotAny;
	}

#if PLATFORM_LINUX
	// Sends every capture whose copy has completed, oldest first, and frees the slots whose packets
	// the encoder has returned.
	void SendCompletedLinuxCaptures()
	{
		for (FLinuxCaptureSlot& Slot : LinuxCaptureSlots)
		{
			if (Slot.State == ELinuxCaptureSlotState::Copying && Slot.Fence->Poll())
			{
				Slot.Fence->Clear();
				Slot.State = ELinuxCaptureSlotState::Ready;
			}
		}

		while (IsOpen())
		{
			FLinuxCaptureSlot* Oldest = nullptr;
			for (FLinuxCaptureSlot& Slot : LinuxCaptureSlots)
			{
				if (Slot.State == ELinuxCaptureSlotState::Ready && (!Oldest || Slot.CaptureOrder < Oldest->CaptureOrder))
				{
					Oldest = &Slot;
				}
			}
			if (!Oldest)
			{
				return;
			}

			uint64 Timestamp = 0;
			if (!SendFrame(Oldest->Resource, Timestamp))
			{
				// A refused capture is dropped. If the encoder failed, CloseEncoder has emptied the slots.
				if (IsOpen())
				{
					Oldest->State = ELinuxCaptureSlotState::Free;
				}
				continue;
			}
			Oldest->State = ELinuxCaptureSlotState::Encoding;
			Oldest->EncoderTimestamp = Timestamp;

			FTempoEncodedVideoPacket Aggregate;
			uint64 PacketTimestamp = 0;
			if (!ReceivePackets(Aggregate, PacketTimestamp))
			{
				continue;
			}

			// Stamp the packet with the capture it was encoded from, which is the slot just sent unless
			// the encoder holds frames back.
			const FLinuxCaptureSlot* Encoded = Oldest;
			for (const FLinuxCaptureSlot& Slot : LinuxCaptureSlots)
			{
				if (Slot.State == ELinuxCaptureSlotState::Encoding && Slot.EncoderTimestamp == PacketTimestamp)
				{
					Encoded = &Slot;
					break;
				}
			}
			Aggregate.CaptureTime = Encoded->CaptureTime;
			Aggregate.SequenceId = Encoded->SequenceId;
			PacketQueue.Enqueue(MoveTemp(Aggregate));

			// The encoder is done with this frame and every earlier one.
			for (FLinuxCaptureSlot& Slot : LinuxCaptureSlots)
			{
				if (Slot.State == ELinuxCaptureSlotState::Encoding && Slot.EncoderTimestamp <= PacketTimestamp)
				{
					Slot.State = ELinuxCaptureSlotState::Free;
				}
			}
		}
	}
#endif
};

FTempoCameraVideoEncoder::FTempoCameraVideoEncoder()
	: Impl(MakeUnique<FImpl>())
{
}

FTempoCameraVideoEncoder::~FTempoCameraVideoEncoder()
{
	if (Impl.IsValid())
	{
		Impl->CloseEncoder();
	}
}

bool FTempoCameraVideoEncoder::IsOpen() const
{
	return Impl.IsValid() && Impl->IsOpen();
}

void FTempoCameraVideoEncoder::Close()
{
	if (Impl.IsValid())
	{
		Impl->CloseEncoder();
	}
}

bool FTempoCameraVideoEncoder::Configure(const FConfig& NewConfig, uint64 RequestGeneration)
{
	if (!Impl.IsValid() || Impl->bFailed)
	{
		return false;
	}

	const FConfig& Cur = Impl->AppliedConfig;
	const bool bSameTopology =
		Impl->bConfigured
		&& Impl->IsOpen()
		&& Cur.Width == NewConfig.Width
		&& Cur.Height == NewConfig.Height
		&& Cur.Codec == NewConfig.Codec
		&& Cur.H264Profile == NewConfig.H264Profile
		&& Cur.KeyframeInterval == NewConfig.KeyframeInterval
		&& Cur.BitrateKbps == NewConfig.BitrateKbps
		&& Cur.TargetFramerate == NewConfig.TargetFramerate;

	if (bSameTopology)
	{
		return true;
	}

	Impl->AppliedConfig = NewConfig;
	Impl->bConfigured = true;
	// A failure of this open, here or on its first frames, belongs to the requests up to this one.
	Impl->OpenGeneration = RequestGeneration;
	return Impl->ReopenEncoder();
}

uint64 FTempoCameraVideoEncoder::OnRequest()
{
	if (!Impl.IsValid())
	{
		return 0;
	}
	const uint64 RequestGeneration = ++Impl->Generation;
	FScopeLock Lock(&Impl->ErrorMutex);
	// A failure still waiting to be reported belongs to the requests before this one: leave it, and
	// leave the encoder closed, so the failing open is not tried again before its requests are failed.
	if (!Impl->PendingError.IsSet())
	{
		Impl->bFailed = false;
	}
	return RequestGeneration;
}

bool FTempoCameraVideoEncoder::TakeError(FError& OutError)
{
	if (!Impl.IsValid())
	{
		return false;
	}
	FScopeLock Lock(&Impl->ErrorMutex);
	if (!Impl->PendingError.IsSet())
	{
		return false;
	}
	OutError = MoveTemp(Impl->PendingError.GetValue());
	Impl->PendingError.Reset();
	return true;
}

void FTempoCameraVideoEncoder::Rearm()
{
	if (Impl.IsValid())
	{
		FScopeLock Lock(&Impl->ErrorMutex);
		if (!Impl->PendingError.IsSet())
		{
			Impl->bFailed = false;
		}
	}
}

void FTempoCameraVideoEncoder::EncodeRenderTarget_RenderThread(UTextureRenderTarget2D* RenderTarget, double CaptureTime, int32 SequenceId)
{
	check(IsInRenderingThread());

	if (!Impl.IsValid() || !Impl->IsOpen() || !RenderTarget)
	{
		return;
	}

	FTextureRenderTargetResource* RTResource = RenderTarget->GetRenderTargetResource();
	if (!RTResource)
	{
		return;
	}

	FTextureRHIRef Texture = RTResource->GetRenderTargetTexture();
	if (!Texture.IsValid())
	{
		return;
	}

	const TSharedRef<FAVDevice> EncoderDevice = Impl->Encoder->GetDevice().ToSharedRef();

	// On Mac/Linux the camera's RT lacks the platform flag the encoder backend needs, so we copy it
	// into resources of our own before submitting (on Linux, the fenced capture slots of FImpl):
	//   - Mac (VideoToolbox via Metal): CPUReadback. The RHI->Metal resource transform asserts on it.
	//   - Linux (NVENC via Vulkan->CUDA interop): External. NVCodecs imports the Vulkan image via
	//     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, then cuExternalMemoryGetMappedMipmappedArray
	//     it for the encoder. The External flag is what tells the RHI to allocate the image's
	//     memory with VK_EXPORT_MEMORY_ALLOCATE_INFO + use VK_IMAGE_TILING_OPTIMAL. Without it,
	//     CUDA reports "Failed to bind mipmappedArray".
	// On Windows a direct wrapper around the live camera RT races the render pass. NVENC then sees
	// intermittent cleared/black contents. Copy into dedicated shareable textures and submit each
	// one only after its GPU fence has completed.
#if !PLATFORM_LINUX
	double EncodedCaptureTime = CaptureTime;
	int32 EncodedSequenceId = SequenceId;
	TSharedPtr<FVideoResourceRHI> InputResource;
#endif
#if PLATFORM_WINDOWS
	{
		constexpr int32 NumCaptureSlots = 3;
		if (Impl->WindowsCaptureSlots.Num() == 0)
		{
			ETextureCreateFlags CaptureFlags = ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Shared;
			if (EnumHasAnyFlags(Texture->GetDesc().Flags, ETextureCreateFlags::SRGB))
			{
				CaptureFlags |= ETextureCreateFlags::SRGB;
			}

			Impl->WindowsCaptureSlots.SetNum(NumCaptureSlots);
			for (int32 SlotIndex = 0; SlotIndex < NumCaptureSlots; ++SlotIndex)
			{
				FRHITextureCreateDesc CaptureDesc = FRHITextureCreateDesc::Create2D(
					TEXT("TempoCameraVideoCapture"),
					Texture->GetSizeX(),
					Texture->GetSizeY(),
					Texture->GetFormat());
				CaptureDesc.SetClearValue(FClearValueBinding::None)
					.SetFlags(CaptureFlags)
					.SetInitialState(ERHIAccess::Present);
				CaptureDesc.DetermineInititialState();

				FImpl::FWindowsCaptureSlot& Slot = Impl->WindowsCaptureSlots[SlotIndex];
				Slot.Texture = FRHICommandListExecutor::GetImmediateCommandList().CreateTexture(CaptureDesc);
				Slot.Fence = GDynamicRHI->RHICreateGPUFence(TEXT("TempoCameraVideoCaptureFence"));
				if (!Slot.Texture.IsValid() || !Slot.Fence.IsValid())
				{
					UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder: failed to allocate a Windows capture slot."));
					Impl->WindowsCaptureSlots.Reset();
					return;
				}
			}
		}

		int32 CompletedSlotIndex = INDEX_NONE;
		for (int32 SlotIndex = 0; SlotIndex < Impl->WindowsCaptureSlots.Num(); ++SlotIndex)
		{
			FImpl::FWindowsCaptureSlot& Slot = Impl->WindowsCaptureSlots[SlotIndex];
			if (Slot.bCopyPending && Slot.Fence->Poll())
			{
				Slot.Fence->Clear();
				Slot.bCopyPending = false;
				Slot.bReady = true;
			}
			if (CompletedSlotIndex == INDEX_NONE && Slot.bReady)
			{
				CompletedSlotIndex = SlotIndex;
			}
		}

		int32 CaptureSlotIndex = INDEX_NONE;
		for (int32 SlotOffset = 0; SlotOffset < Impl->WindowsCaptureSlots.Num(); ++SlotOffset)
		{
			const int32 SlotIndex = (Impl->NextWindowsCaptureSlot + SlotOffset) % Impl->WindowsCaptureSlots.Num();
			const FImpl::FWindowsCaptureSlot& Slot = Impl->WindowsCaptureSlots[SlotIndex];
			if (!Slot.bCopyPending && !Slot.bReady)
			{
				CaptureSlotIndex = SlotIndex;
				break;
			}
		}

		if (CaptureSlotIndex != INDEX_NONE)
		{
			FImpl::FWindowsCaptureSlot& CaptureSlot = Impl->WindowsCaptureSlots[CaptureSlotIndex];
			FRHICommandListImmediate& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
			RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
			RHICmdList.Transition(FRHITransitionInfo(CaptureSlot.Texture, ERHIAccess::Unknown, ERHIAccess::CopyDest));
			RHICmdList.CopyTexture(Texture, CaptureSlot.Texture, {});
			RHICmdList.WriteGPUFence(CaptureSlot.Fence);
			CaptureSlot.CaptureTime = CaptureTime;
			CaptureSlot.SequenceId = SequenceId;
			CaptureSlot.bCopyPending = true;
			Impl->NextWindowsCaptureSlot = (CaptureSlotIndex + 1) % Impl->WindowsCaptureSlots.Num();
		}

		if (CompletedSlotIndex == INDEX_NONE)
		{
			// The first callback primes the asynchronous copy. Later callbacks consume completed slots.
			return;
		}

		FImpl::FWindowsCaptureSlot& CompletedSlot = Impl->WindowsCaptureSlots[CompletedSlotIndex];
		EncodedCaptureTime = CompletedSlot.CaptureTime;
		EncodedSequenceId = CompletedSlot.SequenceId;
		FVideoResourceRHI::FRawData Raw;
		Raw.Texture = CompletedSlot.Texture;
		Raw.FenceValue = 0;
		InputResource = MakeShareable(new FVideoResourceRHI(EncoderDevice, Raw));
		CompletedSlot.bReady = false;
	}
#else
	constexpr ETextureCreateFlags StagingFlags =
#if PLATFORM_APPLE
		ETextureCreateFlags::CPUReadback;
#elif PLATFORM_LINUX
		ETextureCreateFlags::External;
#else
		ETextureCreateFlags::None;
#endif

	const FVideoDescriptor Desc = FVideoResourceRHI::GetDescriptorFrom(EncoderDevice, Texture);

	// VideoToolbox only accepts BGRA8 or ABGR10 source pixel buffers; NVENC/AMF likewise have a
	// short list of supported formats. If the camera RT is in a format the backend doesn't
	// understand (e.g. PF_A16B16G16R16, used when bDepthEnabled flips on so depth bytes can be
	// packed into the high half of each 16-bit channel), the encoder hits an `unimplemented()`
	// inside ApplyConfig() on Mac and crashes. Bail out cleanly and warn once per format change.
	const EPixelFormat SrcFormat = static_cast<EPixelFormat>(Desc.Format);
	if (SrcFormat != PF_B8G8R8A8 && SrcFormat != PF_A2B10G10R10)
	{
		if (Impl->LastWarnedUnsupportedFormat != SrcFormat)
		{
			UE_LOG(LogTempoSensors, Warning,
				TEXT("FTempoCameraVideoEncoder: source RT pixel format %s is not supported by the H.264 encoder backend; "
					 "skipping video encode. This typically happens when a depth subscriber flips the camera to PF_A16B16G16R16. "
					 "Disable depth subscribers (or stop streaming) to recover."),
				GetPixelFormatString(SrcFormat));
			Impl->LastWarnedUnsupportedFormat = SrcFormat;
		}
		return;
	}
	Impl->LastWarnedUnsupportedFormat = PF_Unknown;

#if PLATFORM_LINUX
	{
		constexpr int32 NumCaptureSlots = 3;
		if (Impl->LinuxCaptureSlots.Num() != 0 && Impl->LinuxCaptureSlots[0].Resource->GetDescriptor() != Desc)
		{
			Impl->ResetLinuxCaptureSlots();
		}
		if (Impl->LinuxCaptureSlots.Num() == 0)
		{
			Impl->LinuxCaptureSlots.SetNum(NumCaptureSlots);
			for (FImpl::FLinuxCaptureSlot& Slot : Impl->LinuxCaptureSlots)
			{
				Slot.Resource = FVideoResourceRHI::Create(EncoderDevice, Desc, StagingFlags);
				Slot.Fence = GDynamicRHI->RHICreateGPUFence(TEXT("TempoCameraVideoCaptureFence"));
				if (!Slot.Resource.IsValid() || !Slot.Fence.IsValid())
				{
					// End the streams with the reason rather than trying again every frame. A new request
					// tries again.
					Impl->Fail(FTempoCameraVideoEncoder::EErrorKind::InitFailed,
						FString::Printf(TEXT("could not allocate the encoder's %ux%u capture textures."),
							Impl->AppliedConfig.Width, Impl->AppliedConfig.Height));
					Impl->CloseEncoder();
					return;
				}
			}
		}

		// Send the completed captures first, which frees their slots for this one.
		Impl->SendCompletedLinuxCaptures();
		if (!Impl->IsOpen())
		{
			return;
		}

		FImpl::FLinuxCaptureSlot* CaptureSlot = nullptr;
		for (FImpl::FLinuxCaptureSlot& Slot : Impl->LinuxCaptureSlots)
		{
			if (Slot.State == FImpl::ELinuxCaptureSlotState::Free)
			{
				CaptureSlot = &Slot;
				break;
			}
		}
		if (!CaptureSlot)
		{
			if (Impl->LinuxDroppedCaptures++ == 0)
			{
				UE_LOG(LogTempoSensors, Warning,
					TEXT("FTempoCameraVideoEncoder: all %d capture slots are still being copied or encoded, so captures are "
						 "dropped until one is free (first dropped: sequence id %d)."), NumCaptureSlots, SequenceId);
			}
			return;
		}
		if (Impl->LinuxDroppedCaptures > 0)
		{
			UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder: a capture slot is free again after %d captures were dropped."),
				Impl->LinuxDroppedCaptures);
			Impl->LinuxDroppedCaptures = 0;
		}

		const FTextureRHIRef& SlotTexture = CaptureSlot->Resource->GetRaw().Texture;
		FRHICommandListImmediate& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
		RHICmdList.Transition(FRHITransitionInfo(SlotTexture, ERHIAccess::Unknown, ERHIAccess::CopyDest));
		RHICmdList.CopyTexture(Texture, SlotTexture, {});
		// The camera's target goes back to Present, where FVideoResourceRHI::CopyFrom leaves a copy
		// source. The slot stays in CopyDest: CUDA reads it outside the RHI, which has no state for that.
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::Present));
		RHICmdList.WriteGPUFence(CaptureSlot->Fence);
		CaptureSlot->CaptureTime = CaptureTime;
		CaptureSlot->SequenceId = SequenceId;
		CaptureSlot->CaptureOrder = Impl->NextLinuxCaptureOrder++;
		CaptureSlot->State = FImpl::ELinuxCaptureSlotState::Copying;
		// Sent once its fence has completed, on a later render frame.
	}
#else
	if (!Impl->StagingResource.IsValid()
		|| Impl->StagingResource->GetDescriptor() != Desc)
	{
		Impl->StagingResource = FVideoResourceRHI::Create(
			EncoderDevice,
			Desc,
			StagingFlags);
		if (!Impl->StagingResource.IsValid())
		{
			UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder: failed to allocate staging FVideoResourceRHI."));
			return;
		}
	}
	Impl->StagingResource->CopyFrom(Texture);
	InputResource = Impl->StagingResource;
#endif
#endif

#if !PLATFORM_LINUX
	uint64 Timestamp = 0;
	if (!Impl->SendFrame(InputResource, Timestamp))
	{
		return;
	}

	FTempoEncodedVideoPacket Aggregate;
	uint64 PacketTimestamp = 0;
	if (Impl->ReceivePackets(Aggregate, PacketTimestamp))
	{
		Aggregate.CaptureTime = EncodedCaptureTime;
		Aggregate.SequenceId = EncodedSequenceId;
		Impl->PacketQueue.Enqueue(MoveTemp(Aggregate));
	}
#endif
}

void FTempoCameraVideoEncoder::SendCompletedCaptures_RenderThread()
{
	check(IsInRenderingThread());
#if PLATFORM_LINUX
	if (Impl.IsValid() && Impl->IsOpen())
	{
		Impl->SendCompletedLinuxCaptures();
	}
#endif
}

bool FTempoCameraVideoEncoder::DequeuePacket(FTempoEncodedVideoPacket& OutPacket)
{
	return Impl.IsValid() && Impl->PacketQueue.Dequeue(OutPacket);
}

void FTempoCameraVideoEncoder::DrainPackets(TArray<FTempoEncodedVideoPacket>& OutPackets)
{
	if (!Impl.IsValid())
	{
		return;
	}
	FTempoEncodedVideoPacket Packet;
	while (Impl->PacketQueue.Dequeue(Packet))
	{
		OutPackets.Add(MoveTemp(Packet));
	}
}
