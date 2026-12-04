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

#if PLATFORM_MAC
// First, as VTCodecs' VT.h does: it includes CoreServices with Unreal's FVector clash worked around.
#include "Mac/MacSystemIncludes.h"
#include <CoreMedia/CoreMedia.h>
#endif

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
	// at ~0.1 bits/pixel/frame at 30fps â€” a generic streaming-quality target.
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

	enum class ECaptureSlotState : uint8
	{
		Free,
		// The copy into the slot is recorded; its fence has not completed.
		Copying,
		// The copy has completed; the slot waits to be sent.
		Ready,
		// Sent to the encoder, which has not yet returned its packet (Linux only: see below).
		Encoding,
	};

	struct FCaptureSlot
	{
		// The texture the capture is copied into.
		FTextureRHIRef Texture;
		// Linux and Mac: the slot's encoder resource, which owns Texture, created with the flag the
		// backend needs (External for NVCodecs to import it into CUDA, CPUReadback for VideoToolbox to
		// read its bytes). Windows: unset; a wrapper around Texture is made per send.
		TSharedPtr<FVideoResourceRHI> Resource;
		FGPUFenceRHIRef Fence;
		double CaptureTime = 0.0;
		int32 SequenceId = 0;
		// Orders captures, so ready slots are sent oldest first.
		uint64 CaptureOrder = 0;
		// The encoder timestamp the slot was sent with, which its packet carries back.
		uint64 EncoderTimestamp = 0;
		ECaptureSlotState State = ECaptureSlotState::Free;
	};

	// A frame sent to the encoder whose packet has not come back, so the packet can be stamped with
	// the capture it was encoded from even when the encoder holds frames back.
	struct FInFlightFrame
	{
		uint64 EncoderTimestamp = 0;
		double CaptureTime = 0.0;
		int32 SequenceId = 0;
	};

	// The encoder must not read the camera's live render target. On Linux NVENC reads its input
	// through CUDA, which does not wait for a copy the RHI command list has only recorded, so a
	// resource copied and sent in one callback is encoded with the previous copy's pixels. On Windows
	// a direct wrapper around the live target races the render pass, and NVENC sees intermittent
	// cleared/black contents. On Mac VideoToolbox copies the resource's bytes out on the CPU as it is
	// sent, before a copy recorded in the same callback has run. So each capture is copied into a
	// slot and sent once its GPU fence has completed, stamped with that capture's own time and
	// sequence id. Ready slots are sent oldest first, all of them at once, and also on render frames
	// without a new capture (SendCompletedCaptures_RenderThread), so a capture neither waits for the
	// next one nor is overtaken by it. The fences are only polled, so this never blocks the render thread.
	// On Linux a slot is not reused until the encoder has returned its packet: CUDA reads it outside
	// the RHI's ordering, so only the packet shows that the encoder is done with it. On Windows a slot
	// is free once sent, as it always was there: AMF holds several frames before its first packet,
	// which would leave every slot waiting on a packet that needs another frame. On Mac a slot is free
	// once sent too, since VideoToolbox has copied its bytes by then.
	TArray<FCaptureSlot> CaptureSlots;
	TArray<FInFlightFrame> InFlightFrames;
	uint64 NextCaptureOrder = 0;
	// Captures dropped since the last one that found a free slot, for one warning per stall.
	int32 DroppedCaptures = 0;

	void ResetCaptureSlots()
	{
		CaptureSlots.Reset();
		InFlightFrames.Reset();
		NextCaptureOrder = 0;
		DroppedCaptures = 0;
	}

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
		ResetCaptureSlots();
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
		ResetCaptureSlots();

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
		// EH264EntropyCodingMode::Auto maps to a null CFStringRef in the H264â†’VT config transform,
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

#if PLATFORM_MAC
		// VideoToolbox does not hand a frame's timestamp back as sent: its packet carries the frame's
		// presentation time, in host clock units, which VTCodecs derives from the timestamp as below
		// (TVideoEncoderVT::SendFrame and HandlePacket).
		OutTimestamp = CMClockConvertHostTimeToSystemUnits(CMTimeMakeWithSeconds(Timestamp / 1000000.0f, NSEC_PER_SEC));
#else
		OutTimestamp = Timestamp;
#endif
		++FrameCount;
		return true;
	}

	// Takes whatever packets the encoder has finished. NVENC/VT are typically one-in-one-out at low
	// latency, so this usually pulls exactly one packet per frame. When the codec splits one access
	// unit into multiple FVideoPackets (e.g. SPS/PPS + slice NALs on an IDR), the Annex-B bytes are
	// concatenated into OutAggregate so each frame maps 1:1 to a wire VideoFrame. OutTimestamp is the
	// encoder timestamp of the frame they belong to. False when there were none.
	// VideoToolbox encodes asynchronously, so several frames' packets can be waiting, one packet per
	// frame: there it takes one.
	bool ReceivePackets(FTempoEncodedVideoPacket& OutAggregate, uint64& OutTimestamp)
	{
		bool bGotAny = false;
		FVideoPacket RawPacket;
		while (!(PLATFORM_MAC && bGotAny) && Encoder->ReceivePacket(RawPacket).IsSuccess())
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

	// Takes a finished frame from the encoder, if there is one, and queues it stamped with the capture
	// it was encoded from. False when there was none.
	bool ReceiveEncodedFrame()
	{
		FTempoEncodedVideoPacket Aggregate;
		uint64 PacketTimestamp = 0;
		if (!ReceivePackets(Aggregate, PacketTimestamp))
		{
			return false;
		}
		if (InFlightFrames.IsEmpty())
		{
			return true;
		}

		// Stamp the packet with the capture it was encoded from: the in-flight frame whose timestamp it
		// carries. Failing that, the frame just sent, or on Mac the oldest one, since VideoToolbox
		// returns frames in the order they were sent, later.
		int32 EncodedIndex = InFlightFrames.IndexOfByPredicate(
			[PacketTimestamp](const FInFlightFrame& Frame) { return Frame.EncoderTimestamp == PacketTimestamp; });
		if (EncodedIndex == INDEX_NONE)
		{
			EncodedIndex = PLATFORM_MAC ? 0 : InFlightFrames.Num() - 1;
		}
		const FInFlightFrame Encoded = InFlightFrames[EncodedIndex];
		Aggregate.CaptureTime = Encoded.CaptureTime;
		Aggregate.SequenceId = Encoded.SequenceId;
		PacketQueue.Enqueue(MoveTemp(Aggregate));

		// The encoder is done with this frame and every earlier one.
		InFlightFrames.RemoveAt(0, EncodedIndex + 1);
		for (FCaptureSlot& Slot : CaptureSlots)
		{
			if (Slot.State == ECaptureSlotState::Encoding && Slot.EncoderTimestamp <= Encoded.EncoderTimestamp)
			{
				Slot.State = ECaptureSlotState::Free;
			}
		}
		return true;
	}

	// Sends every capture whose copy has completed, oldest first, and frees the slots the encoder is
	// done with.
	void SendCompletedCaptures()
	{
		for (FCaptureSlot& Slot : CaptureSlots)
		{
			if (Slot.State == ECaptureSlotState::Copying && Slot.Fence->Poll())
			{
				Slot.Fence->Clear();
				Slot.State = ECaptureSlotState::Ready;
			}
		}

		while (IsOpen())
		{
			FCaptureSlot* Oldest = nullptr;
			for (FCaptureSlot& Slot : CaptureSlots)
			{
				if (Slot.State == ECaptureSlotState::Ready && (!Oldest || Slot.CaptureOrder < Oldest->CaptureOrder))
				{
					Oldest = &Slot;
				}
			}
			if (!Oldest)
			{
#if PLATFORM_MAC
				// VideoToolbox finishes a frame after SendFrame returns, so its packet is taken on a later
				// render frame, whether or not that one has a capture to send.
				while (IsOpen() && ReceiveEncodedFrame())
				{
				}
#endif
				return;
			}

#if PLATFORM_WINDOWS
			FVideoResourceRHI::FRawData Raw;
			Raw.Texture = Oldest->Texture;
			Raw.FenceValue = 0;
			const TSharedPtr<FVideoResourceRHI> Input = MakeShareable(new FVideoResourceRHI(Encoder->GetDevice().ToSharedRef(), Raw));
#else
			const TSharedPtr<FVideoResourceRHI> Input = Oldest->Resource;
#endif
			uint64 Timestamp = 0;
			if (!SendFrame(Input, Timestamp))
			{
				// A refused capture is dropped. If the encoder failed, CloseEncoder has emptied the slots.
				if (IsOpen())
				{
					Oldest->State = ECaptureSlotState::Free;
				}
				continue;
			}
			InFlightFrames.Add({ Timestamp, Oldest->CaptureTime, Oldest->SequenceId });
#if PLATFORM_LINUX
			Oldest->State = ECaptureSlotState::Encoding;
			Oldest->EncoderTimestamp = Timestamp;
#else
			Oldest->State = ECaptureSlotState::Free;
#endif

			ReceiveEncodedFrame();
		}
	}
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

	// Each capture is copied into a fenced capture slot of FImpl, sent once its copy has completed
	// (FImpl::SendCompletedCaptures). Windows' slots are shareable textures: a direct wrapper around
	// the live camera RT races the render pass, and NVENC then sees intermittent cleared/black
	// contents.
	constexpr int32 NumCaptureSlots = 3;
#if PLATFORM_WINDOWS
	{
		const FTextureRHIRef& FirstSlotTexture = Impl->CaptureSlots.Num() != 0 ? Impl->CaptureSlots[0].Texture : FTextureRHIRef();
		if (FirstSlotTexture.IsValid()
			&& (FirstSlotTexture->GetSizeX() != Texture->GetSizeX() || FirstSlotTexture->GetSizeY() != Texture->GetSizeY()
				|| FirstSlotTexture->GetFormat() != Texture->GetFormat()))
		{
			Impl->ResetCaptureSlots();
		}
		if (Impl->CaptureSlots.Num() == 0)
		{
			ETextureCreateFlags CaptureFlags = ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::Shared;
			if (EnumHasAnyFlags(Texture->GetDesc().Flags, ETextureCreateFlags::SRGB))
			{
				CaptureFlags |= ETextureCreateFlags::SRGB;
			}

			Impl->CaptureSlots.SetNum(NumCaptureSlots);
			for (FImpl::FCaptureSlot& Slot : Impl->CaptureSlots)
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

				Slot.Texture = FRHICommandListExecutor::GetImmediateCommandList().CreateTexture(CaptureDesc);
				Slot.Fence = GDynamicRHI->RHICreateGPUFence(TEXT("TempoCameraVideoCaptureFence"));
				if (!Slot.Texture.IsValid() || !Slot.Fence.IsValid())
				{
					UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder: failed to allocate a Windows capture slot."));
					Impl->ResetCaptureSlots();
					return;
				}
			}
		}
	}
#else
	// On Mac/Linux the camera's RT lacks the platform flag the encoder backend needs, so the capture
	// slots are resources of our own, created with it:
	//   - Mac (VideoToolbox via Metal): CPUReadback. The RHI->Metal resource transform asserts on it.
	//   - Linux (NVENC via Vulkan->CUDA interop): External. NVCodecs imports the Vulkan image via
	//     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, then cuExternalMemoryGetMappedMipmappedArray
	//     it for the encoder. The External flag is what tells the RHI to allocate the image's
	//     memory with VK_EXPORT_MEMORY_ALLOCATE_INFO + use VK_IMAGE_TILING_OPTIMAL. Without it,
	//     CUDA reports "Failed to bind mipmappedArray".
	constexpr ETextureCreateFlags StagingFlags =
#if PLATFORM_LINUX
		ETextureCreateFlags::External;
#else
		ETextureCreateFlags::CPUReadback;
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

	if (Impl->CaptureSlots.Num() != 0 && Impl->CaptureSlots[0].Resource->GetDescriptor() != Desc)
	{
		Impl->ResetCaptureSlots();
	}
	if (Impl->CaptureSlots.Num() == 0)
	{
		Impl->CaptureSlots.SetNum(NumCaptureSlots);
		for (FImpl::FCaptureSlot& Slot : Impl->CaptureSlots)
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
			Slot.Texture = Slot.Resource->GetRaw().Texture;
		}
	}
#endif

	// Send the completed captures first, which frees their slots for this one.
	Impl->SendCompletedCaptures();
	if (!Impl->IsOpen())
	{
		return;
	}

	FImpl::FCaptureSlot* CaptureSlot = nullptr;
	for (FImpl::FCaptureSlot& Slot : Impl->CaptureSlots)
	{
		if (Slot.State == FImpl::ECaptureSlotState::Free)
		{
			CaptureSlot = &Slot;
			break;
		}
	}
	if (!CaptureSlot)
	{
		if (Impl->DroppedCaptures++ == 0)
		{
			UE_LOG(LogTempoSensors, Warning,
				TEXT("FTempoCameraVideoEncoder: all %d capture slots are still being copied or encoded, so captures are "
					 "dropped until one is free (first dropped: sequence id %d)."), NumCaptureSlots, SequenceId);
		}
		return;
	}
	if (Impl->DroppedCaptures > 0)
	{
		UE_LOG(LogTempoSensors, Warning, TEXT("FTempoCameraVideoEncoder: a capture slot is free again after %d captures were dropped."),
			Impl->DroppedCaptures);
		Impl->DroppedCaptures = 0;
	}

	FRHICommandListImmediate& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
	RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
	RHICmdList.Transition(FRHITransitionInfo(CaptureSlot->Texture, ERHIAccess::Unknown, ERHIAccess::CopyDest));
	RHICmdList.CopyTexture(Texture, CaptureSlot->Texture, {});
#if !PLATFORM_WINDOWS
	// The camera's target goes back to Present, where FVideoResourceRHI::CopyFrom leaves a copy
	// source. The slot stays in CopyDest: CUDA (Linux) and VideoToolbox (Mac) read it outside the RHI,
	// which has no state for that.
	RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::Present));
#endif
	RHICmdList.WriteGPUFence(CaptureSlot->Fence);
	CaptureSlot->CaptureTime = CaptureTime;
	CaptureSlot->SequenceId = SequenceId;
	CaptureSlot->CaptureOrder = Impl->NextCaptureOrder++;
	CaptureSlot->State = FImpl::ECaptureSlotState::Copying;
	// Sent once its fence has completed, on a later render frame.
}

void FTempoCameraVideoEncoder::SendCompletedCaptures_RenderThread()
{
	check(IsInRenderingThread());
	if (Impl.IsValid() && Impl->IsOpen())
	{
		Impl->SendCompletedCaptures();
	}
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
