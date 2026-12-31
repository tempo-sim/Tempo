// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Containers/Queue.h"
#include "HAL/Thread.h"
#include "Misc/ScopeLock.h"

#include <atomic>
#include "TempoServiceProvider.h"
#include "TempoSharedMemory.h"
#include "TempoWriteStats.h"

// gRPC's port_platform.h includes <windows.h> directly. Route it through Unreal's MinWindows.h
// first so the Windows headers are trimmed and their macros are scrubbed afterwards. gRPC's
// atm_windows.h also uses the Win32 Interlocked* and MemoryBarrier macros, which Unreal hides.
#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/AllowWindowsPlatformAtomics.h"
#ifndef MemoryBarrier
#define MemoryBarrier() FPlatformMisc::MemoryBarrier()
#define TEMPO_DEFINED_MEMORY_BARRIER
#endif
#endif
#include <grpcpp/grpcpp.h>
#if PLATFORM_WINDOWS
#ifdef TEMPO_DEFINED_MEMORY_BARRIER
#undef MemoryBarrier
#undef TEMPO_DEFINED_MEMORY_BARRIER
#endif
#include "Windows/HideWindowsPlatformAtomics.h"
#include "Windows/HideWindowsPlatformTypes.h"
#endif

template <class ResponseType>
using TResponseDelegate = TDelegate<void(const ResponseType&, grpc::Status)>;

namespace grpc
{
	static const Status Status_OK;
	class Alarm;
}

template <class AsyncServiceType, class RequestType, class ResponseType, template <class> class ResponderType, class UserObjectType, bool Const>
struct TRequestHandler
{
	typedef AsyncServiceType HandlerServiceType;
	typedef RequestType HandlerRequestType;
	typedef ResponseType HandlerResponseType;
	typedef ResponderType<ResponseType> HandlerResponderType;
	typedef UserObjectType HandlerUserObjectType;

	typedef typename TMemFunPtrType<false, AsyncServiceType, void(grpc::ServerContext*, RequestType*, ResponderType<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*)>::Type AcceptFuncType;
	typedef typename TMemFunPtrType<Const, UserObjectType, void(const RequestType&, const TResponseDelegate<ResponseType>&)>::Type HandleFuncType;

	TRequestHandler(AcceptFuncType AcceptFuncIn, HandleFuncType HandleFuncIn)
		: AcceptFunc(AcceptFuncIn), HandleFunc(HandleFuncIn)
	{
		static_assert(std::is_base_of_v<grpc::Service, AsyncServiceType>);
	}

	void Init(AsyncServiceType* Service)
	{
		AcceptDelegate.BindRaw(Service, AcceptFunc);
	}

	// Marks an RPC that may only run in a game frame, inside a world tick: one that changes the step
	// grid, loads or leaves a level, or changes engine state. While a game frame is part-way through
	// its steps, its requests are held until the stepping client's Steps finish it, or, if no Step
	// comes within Tempo.StepWaitTimeoutMs, until the game frame has run the rest of its steps on its
	// own. They are handled in its frame.
	TRequestHandler GameFrameOnly() const
	{
		TRequestHandler Handler(*this);
		Handler.bGameFrameOnly = true;
		return Handler;
	}

	bool IsGameFrameOnly() const { return bGameFrameOnly; }

	// The new request's event goes to CompletionQueue, and the events of the operations on its call to CallCompletionQueue.
	void AcceptRequests(grpc::ServerContext* Context, RequestType* Request, ResponderType<ResponseType>* Responder, grpc::CompletionQueue* CallCompletionQueue, grpc::ServerCompletionQueue* CompletionQueue, void* Tag)
	{
		check(AcceptDelegate.IsBound());
		AcceptDelegate.Execute(Context, Request, Responder, CallCompletionQueue, CompletionQueue, Tag);
	}

	void HandleRequest(const RequestType& Request, const TResponseDelegate<ResponseType>& ResponseDelegate)
	{
		if (!HandleDelegate.ExecuteIfBound(Request, ResponseDelegate))
		{
			ResponseDelegate.ExecuteIfBound(ResponseType(), grpc::Status(grpc::UNAVAILABLE, "Service is not active"));
		}
	}

	void Activate(UserObjectType* UserObject)
	{
		if (!ensureAlwaysMsgf(!UserObject->HasAnyFlags(RF_ClassDefaultObject), TEXT("Activate called on CDO! Do not call ActivateService from RegisterServices.")))
		{
			return;
		}
		ensureAlwaysMsgf(!HandleDelegate.IsBound() || HandleDelegate.IsBoundToObject(UserObject), TEXT("Handle delegate was already bound to another object."));
		HandleDelegate.BindUObject(UserObject, HandleFunc);
		ActiveObject = UserObject;
	}

	void Deactivate()
	{
		HandleDelegate.Unbind();
		ActiveObject.Reset();
	}

	const FWeakObjectPtr& GetActiveObject() const
	{
		return ActiveObject;
	}

private:
	AcceptFuncType AcceptFunc;
	HandleFuncType HandleFunc;
	TDelegate<void(const RequestType&, const TResponseDelegate<ResponseType>&)> HandleDelegate;
	TDelegate<void(grpc::ServerContext*, RequestType*, ResponderType<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*)> AcceptDelegate;
	FWeakObjectPtr ActiveObject;
	bool bGameFrameOnly = false;
};

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType, bool Const>
using TSimpleRequestHandler = TRequestHandler<ServiceType, RequestType, ResponseType, grpc::ServerAsyncResponseWriter, UserObjectType, Const>;

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType, bool Const>
using TStreamingRequestHandler = TRequestHandler<ServiceType, RequestType, ResponseType, grpc::ServerAsyncWriter, UserObjectType, Const>;

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType>
TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, false>
SimpleRequestHandler(void(ServiceType::*AcceptFunc)(grpc::ServerContext*, RequestType*, grpc::ServerAsyncResponseWriter<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*),
	void(UserObjectType::*HandleFunc)(const RequestType&, const TResponseDelegate<ResponseType>&))
{
	return TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, false>(AcceptFunc, HandleFunc);
}

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType>
TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, true>
SimpleRequestHandler(void(ServiceType::*AcceptFunc)(grpc::ServerContext*, RequestType*, grpc::ServerAsyncResponseWriter<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*),
	void(UserObjectType::*HandleFunc)(const RequestType&, const TResponseDelegate<ResponseType>&) const)
{
	return TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, true>(AcceptFunc, HandleFunc);
}

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType>
TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, false>
StreamingRequestHandler(void(ServiceType::*AcceptFunc)(grpc::ServerContext*, RequestType*, grpc::ServerAsyncWriter<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*),
	void(UserObjectType::*HandleFunc)(const RequestType&, const TResponseDelegate<ResponseType>&))
{
	return TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, false>(AcceptFunc, HandleFunc);
}

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType>
TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, true>
StreamingRequestHandler(void(ServiceType::*AcceptFunc)(grpc::ServerContext*, RequestType*, grpc::ServerAsyncWriter<ResponseType>*, grpc::CompletionQueue*, grpc::ServerCompletionQueue*, void*),
	void(UserObjectType::*HandleFunc)(const RequestType&, const TResponseDelegate<ResponseType>&) const)
{
	return TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, true>(AcceptFunc, HandleFunc);
}

/**
 * A request manager manages the lifecycle of one gRPC request.
 * This interface allows ownership by the FTempoServer without visibility into the concrete handler types.
 */
struct FRequestManager : TSharedFromThis<FRequestManager>
{
	virtual ~FRequestManager() = default;
	enum EState { UNINITIALIZED, REQUESTED, HANDLING, RESPONDING, FINISHING };
	virtual EState GetState() const = 0;
	virtual bool HasUnflushedWork() const = 0;
	// A streaming request's writes and finish complete on StreamCompletionQueue (see FTempoServer::StreamThread);
	// everything else on CompletionQueue.
	virtual void Init(grpc::ServerCompletionQueue* CompletionQueue, grpc::CompletionQueue* StreamCompletionQueue) = 0;
	virtual void HandleAndRespond() = 0;
	// On the stream thread, for a write or finish of this request. Returns whether it handled the event there;
	// one it did not is handed to the game thread, as its tag.
	virtual bool HandleStreamEvent(bool bOk) { return false; }
	virtual int32 GetTag() const = 0;
	virtual FRequestManager* Duplicate(int32 NewTag) const = 0;
	virtual const FName GetServiceName() const = 0;
	virtual bool IsGameFrameOnly() const = 0;
	virtual void Activate(UObject* Object) = 0;
	virtual void Deactivate() = 0;
	virtual const FWeakObjectPtr& GetActiveObject() const = 0;
	// Ends the manager's responses: its delegate does nothing from here on, and takes no further reference to
	// it. Once this returns, nothing but the server holds the manager, so the server calls this before it
	// releases one, and the manager is destroyed on the game thread. See TRequestManagerBase::BindResponseDelegate.
	virtual void Close() = 0;
};

template <class HandlerType>
class TRequestManagerBase: public FRequestManager {
public:
	TRequestManagerBase(int32 TagIn, const FName& ServiceNameIn, const typename HandlerType::HandlerServiceType* ServiceIn, TSharedPtr<HandlerType> HandlerIn)
		: State(UNINITIALIZED), Tag(TagIn), Handler(HandlerIn), ServiceName(ServiceNameIn), Service(ServiceIn), Responder(&Context) {}

	virtual EState GetState() const override { return State; }

	virtual bool HasUnflushedWork() const override
	{
		// A write or finish is in flight — we must wait for the completion event.
		return State == FRequestManager::EState::RESPONDING || State == FRequestManager::EState::FINISHING;
	}

	virtual void Init(grpc::ServerCompletionQueue* CompletionQueue, grpc::CompletionQueue* StreamCompletionQueue) override
	{
		check(State == UNINITIALIZED);
		Handler->AcceptRequests(&Context, &Request, &Responder, GetCallCompletionQueue(CompletionQueue, StreamCompletionQueue), CompletionQueue, &Tag);
		State = REQUESTED;
	}

	virtual int32 GetTag() const override
	{
		return Tag;
	}

	virtual const FName GetServiceName() const override
	{
		return ServiceName;
	}

	virtual bool IsGameFrameOnly() const override
	{
		return Handler->IsGameFrameOnly();
	}

	virtual void Activate(UObject* Object) override
	{
		Handler->Activate(CastChecked<typename HandlerType::HandlerUserObjectType>(Object));
	}

	virtual void Deactivate() override
	{
		Handler->Deactivate();
		if (State == HANDLING)
		{
			Handler->HandleRequest(Request, ResponseDelegate);
		}
	}

	virtual const FWeakObjectPtr& GetActiveObject() const override
	{
		return Handler->GetActiveObject();
	}

	virtual void Close() override
	{
		FScopeLock Lock(&Gate->Mutex);
		Gate->bClosed = true;
	}

protected:
	using ResponseType = typename HandlerType::HandlerResponseType;

	// What the manager and its response delegate share. A delegate may run on any thread (a sensor's decode
	// task responds from a worker) and may outlive the manager, so the lock it takes lives here, not in the
	// manager: a manager destroyed while a worker held a lock of its own freed that lock under it, and on Mac
	// under 5.8, where FCriticalSection's Unlock does not check its owner, the lock rebuilt in that memory then
	// read held for good. A sensors run hung on it.
	struct FResponseGate
	{
		FCriticalSection Mutex;
		bool bClosed = false; // Under Mutex.
	};

	// Binds ResponseDelegate to call OnResponse under the gate's lock, with the manager pinned, unless it is
	// closed. The pin is taken only under the lock and only while the manager is open, and the server keeps
	// its own reference until it closes it, so a pin is never the manager's last reference and none outlasts
	// Close. Not CreateSP/CreateSPLambda: their check that the manager is alive is not made under this lock,
	// and CreateSPLambda's ExecuteIfSafe does not even pin it for the call.
	void BindResponseDelegate()
	{
		ResponseDelegate = TResponseDelegate<ResponseType>::CreateLambda([Gate = Gate, WeakThis = this->AsWeak()](const ResponseType& Response, grpc::Status Result)
		{
			FScopeLock Lock(&Gate->Mutex);
			if (Gate->bClosed)
			{
				return;
			}
			if (const TSharedPtr<FRequestManager> PinnedThis = WeakThis.Pin())
			{
				static_cast<TRequestManagerBase*>(PinnedThis.Get())->OnResponse(Response, Result);
			}
		});
	}

	// A response, with the gate's lock held and the manager open.
	virtual void OnResponse(const ResponseType& Response, grpc::Status Result) = 0;

	virtual grpc::CompletionQueue* GetCallCompletionQueue(grpc::ServerCompletionQueue* CompletionQueue, grpc::CompletionQueue* StreamCompletionQueue) const
	{
		return CompletionQueue;
	}

	// Read on the game thread while a delegate on a worker writes it.
	std::atomic<EState> State;
	int32 Tag;
	const TSharedPtr<HandlerType> Handler;
	const FName ServiceName;
	const typename HandlerType::HandlerServiceType* Service;
	typename HandlerType::HandlerRequestType Request;
	grpc::ServerContext Context;
	typename HandlerType::HandlerResponderType Responder;
	TResponseDelegate<typename HandlerType::HandlerResponseType> ResponseDelegate;
	const TSharedRef<FResponseGate> Gate = MakeShared<FResponseGate>();
};

template <class HandlerType>
class TRequestManager : public TRequestManagerBase<HandlerType>
{
	using TRequestManagerBase<HandlerType>::TRequestManagerBase;
};

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType, bool Const>
class TRequestManager<TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>> :
	public TRequestManagerBase<TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>
{
	using TRequestManagerBase<TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>::TRequestManagerBase;
	using Base = TRequestManagerBase<TSimpleRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>;

public:
	virtual void HandleAndRespond() override
	{
		check(Base::State == FRequestManager::EState::REQUESTED);
		Base::BindResponseDelegate();
		Base::State = FRequestManager::EState::HANDLING;
		Base::Handler->HandleRequest(Base::Request, Base::ResponseDelegate);
	}

	virtual FRequestManager* Duplicate(int32 NewTag) const override
	{
		return new TRequestManager(NewTag, Base::ServiceName, Base::Service, Base::Handler);
	}

protected:
	virtual void OnResponse(const ResponseType& Response, grpc::Status Result) override
	{
		Base::State = FRequestManager::EState::FINISHING;
		Base::Responder.Finish(Response, Result, &(Base::Tag));
	}
};

template <class ServiceType, class RequestType, class ResponseType, class UserObjectType, bool Const>
class TRequestManager<TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>> :
	public TRequestManagerBase<TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>
{
	using TRequestManagerBase<TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>::TRequestManagerBase;
	using Base = TRequestManagerBase<TStreamingRequestHandler<ServiceType, RequestType, ResponseType, UserObjectType, Const>>;

public:
	virtual bool HasUnflushedWork() const override
	{
		FScopeLock Lock(&Base::Gate->Mutex);
		// Either a write/finish is in flight, or we have responses queued behind the in-flight write, or the
		// game thread has yet to ask the handler for more (RESPONDING with bHandedOff).
		return Base::State == FRequestManager::EState::RESPONDING
			|| Base::State == FRequestManager::EState::FINISHING
			|| !ResponseQueue.IsEmpty();
	}

	virtual void HandleAndRespond() override
	{
		check(Base::State == FRequestManager::EState::REQUESTED || Base::State == FRequestManager::EState::RESPONDING);

		if (!Base::ResponseDelegate.IsBound())
		{
			// First invocation for this request. Bind the delegate and run the user handler.
			// The delegate writes immediately if no write is in flight; otherwise it enqueues
			// for the next write-completion event to drain.
			// A sensor's decode task runs this from a worker thread while the stream thread handles this
			// stream's write completions (see UTempoSensorServiceSubsystem::OnBetweenFramesPoll).
			if (FTempoSharedMemoryStream::IsRequested(Base::Context))
			{
				SharedMemory = FTempoSharedMemoryStream::Create(ResponseType::descriptor());
			}
			Base::BindResponseDelegate();
			Base::State = FRequestManager::EState::HANDLING;
			Base::Handler->HandleRequest(Base::Request, Base::ResponseDelegate);
			return;
		}

		// The stream thread handed over a write completion (see HandleStreamEvent). A response written since
		// is in flight, and the stream thread handles its completion. Otherwise, if more responses are
		// queued, write the next one, or else ask the user handler for more.
		bool bResponded;
		{
			FScopeLock Lock(&Base::Gate->Mutex);
			bHandedOff = false;
			if (bWriting)
			{
				return;
			}
			TPair<ResponseType, grpc::Status> ResponseItem;
			bResponded = ResponseQueue.Dequeue(ResponseItem);
			if (bResponded)
			{
				Respond(ResponseItem.Key, ResponseItem.Value);
			}
			else
			{
				Base::State = FRequestManager::EState::HANDLING;
			}
		}
		if (!bResponded)
		{
			Base::Handler->HandleRequest(Base::Request, Base::ResponseDelegate);
		}
	}

	virtual FRequestManager* Duplicate(int32 NewTag) const override
	{
		return new TRequestManager(NewTag, Base::ServiceName, Base::Service, Base::Handler);
	}

	// A write completed: write the next queued response from here, rather than when the game thread next
	// handles events, which it does not while it runs a step. The rest (no queued response, a finish, a
	// failure) is the game thread's, as before.
	virtual bool HandleStreamEvent(bool bOk) override
	{
		FScopeLock Lock(&Base::Gate->Mutex);
		if (WriteIssuedSeconds >= 0.0)
		{
			FTempoWriteStats::RecordWriteCompleted(FPlatformTime::Seconds() - WriteIssuedSeconds);
			WriteIssuedSeconds = -1.0;
		}
		if (!bOk || Base::Gate->bClosed || Base::State != FRequestManager::EState::RESPONDING)
		{
			// A failed write, or the finish: the game thread releases the request. bWriting stays set, so
			// nothing more is written to it.
			return false;
		}
		bWriting = false;
		// While the game thread holds a write completion of this stream, only it finishes the stream, so that
		// completion never finds the stream finishing.
		const TPair<ResponseType, grpc::Status>* Next = ResponseQueue.Peek();
		if (Next && (!bHandedOff || Next->Value.ok()))
		{
			TPair<ResponseType, grpc::Status> ResponseItem;
			ResponseQueue.Dequeue(ResponseItem);
			Respond(ResponseItem.Key, ResponseItem.Value);
			return true;
		}
		if (bHandedOff)
		{
			// The game thread asks the handler for more when it handles the completion it already holds.
			return true;
		}
		bHandedOff = true;
		return false;
	}

	virtual void Close() override
	{
		Base::Close();
		FScopeLock Lock(&Base::Gate->Mutex);
		if (SharedMemory)
		{
			SharedMemory->Close();
		}
	}

protected:
	virtual grpc::CompletionQueue* GetCallCompletionQueue(grpc::ServerCompletionQueue* CompletionQueue, grpc::CompletionQueue* StreamCompletionQueue) const override
	{
		return StreamCompletionQueue;
	}

	virtual void OnResponse(const ResponseType& Response, grpc::Status Result) override
	{
		// On a shared-memory stream, the payload is copied into the ring here, once, and what is written or
		// queued is the small message that refers to it.
		ResponseType Envelope;
		bool bEncoded = false;
		if (SharedMemory && Result.ok())
		{
			bEncoded = SharedMemory->Encode(Response, Envelope);
			// Before the first write, which sends the initial metadata.
			SharedMemory->Announce(Base::Context);
		}
		const ResponseType& ToSend = bEncoded ? Envelope : Response;
		// Written at once when nothing is in flight or queued: while the handler is being asked, or once the
		// stream thread has handed the last write's completion to the game thread, which may be running a step
		// and not get to it for a while. A finish waits for the game thread there (see HandleStreamEvent).
		if (Base::State == FRequestManager::EState::HANDLING
			|| (bHandedOff && !bWriting && Result.ok() && ResponseQueue.IsEmpty()))
		{
			Respond(ToSend, Result);
		}
		else
		{
			if (FTempoWriteStats::IsEnabled())
			{
				FTempoWriteStats::RecordQueuedResponse();
			}
			ResponseQueue.Enqueue(TPair<ResponseType, grpc::Status>(ToSend, Result));
		}
	}

	// With the gate's lock held.
	void Respond(const ResponseType& Response, grpc::Status Result)
	{
		bWriting = true;
		if (!Result.ok())
		{
			// Consider non-OK result to mean there are no more responses available.
			Base::State = FRequestManager::EState::FINISHING;
			Base::Responder.Finish(Result, static_cast<FRequestManager*>(this));
			return;
		}
		Base::State = FRequestManager::EState::RESPONDING;
		if (!FTempoWriteStats::IsEnabled())
		{
			Base::Responder.Write(Response, static_cast<FRequestManager*>(this));
			return;
		}
		const int64 Bytes = static_cast<int64>(Response.ByteSizeLong());
		WriteIssuedSeconds = FPlatformTime::Seconds();
		Base::Responder.Write(Response, static_cast<FRequestManager*>(this));
		FTempoWriteStats::RecordWrite(Bytes, FPlatformTime::Seconds() - WriteIssuedSeconds);
	}

	// Under the gate's lock.
	TQueue<TPair<ResponseType, grpc::Status>> ResponseQueue;

	// Under the gate's lock. Whether a write or finish is in flight.
	bool bWriting = false;

	// Under the gate's lock. Whether the game thread holds a write completion of this stream that the stream
	// thread handed over with no response queued, to ask the handler for more. Until it handles it, the stream
	// is RESPONDING whether or not a write is in flight.
	bool bHandedOff = false;

	// The stream's shared-memory channel, if its client asked for one and can have it. Set before the
	// response delegate is bound; used under the gate's lock.
	TUniquePtr<FTempoSharedMemoryStream> SharedMemory;

	// When the write in flight was issued, while write stats are recording; otherwise negative. Under
	// the gate's lock.
	double WriteIssuedSeconds = -1.0;
};

/**
 * Hosts a gRPC server and supports registering arbitrary gRPC services and handlers.
 */
class TEMPOCORE_API FTempoServer : public FTickableGameObject
{
public:
	FTempoServer();
	virtual ~FTempoServer() override;

	static FTempoServer& Get();

	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;
	virtual bool IsTickableInEditor() const override { return true; }
	virtual bool IsTickableWhenPaused() const override { return true; }

	template <class ServiceType, class... HandlerTypes>
	void RegisterService(HandlerTypes... Handlers)
	{
		using AsyncServiceType = typename ServiceType::AsyncService;
		const FName ServiceName(UTF8_TO_TCHAR(ServiceType::service_full_name()));
		if (Services.Contains(ServiceName))
		{
			// Already registered - perhaps by calling Activate before Register
			return;
		}
		AsyncServiceType* Service = new AsyncServiceType();
		Services.Emplace(ServiceName, Service);
		RegisterHandlers<AsyncServiceType, HandlerTypes...>(ServiceName, Service, Handlers...);
	}

	template <class ServiceType>
	void ActivateService(UObject* Object)
	{
		const FName ServiceName(UTF8_TO_TCHAR(ServiceType::service_full_name()));
		ActivateService(ServiceName, Object);
	}

	template <class ServiceType>
	void DeactivateService()
	{
		const FName ServiceName(UTF8_TO_TCHAR(ServiceType::service_full_name()));
		DeactivateService(ServiceName);
	}

	// Handles gRPC events on the game thread until ShouldStop returns true, or for at most
	// TimeoutSeconds. OnPoll runs every PollIntervalSeconds, whether the queue is idle or busy.
	// Returns whether ShouldStop ended it. This is how ATempoWorldSettings serves RPCs between the
	// steps a client advances between frames, outside TickInternal.
	bool PumpEvents(TFunctionRef<bool()> ShouldStop, double TimeoutSeconds, double PollIntervalSeconds, TFunctionRef<void()> OnPoll);

	// Whether a request to an RPC declared GameFrameOnly has been held back, because the game world's
	// ATempoWorldSettings said it had to wait. TickInternal handles held requests first, once it no
	// longer does.
	bool HasHeldRequests() const { return !HeldRequestTags.IsEmpty(); }

	// Whether any request has a write or finish in flight, or responses queued behind one. A stream
	// asks its handler for its next response only once these drain. A stalled request (see
	// FinishWrites) does not count until its write completes.
	bool HasUnflushedWork() const;

	// Handles write and finish completions until no request has unflushed work, and nothing else: any
	// other event, such as a new request, is set aside for the next TickInternal or PumpEvents to handle
	// first, in order. So no new request is handled where this runs, such as inside the world tick
	// before its time has moved. A stream's handler is re-invoked when its last write completes, which
	// every streaming handler answers by registering interest and responding later (see
	// ITempoServiceProvider); one that responded at once would run here, and keep this from draining.
	// Like a FixedStep server tick, it waits as long as the writes take, up to Tempo.WriteStallTimeoutMs:
	// a write completes only once its client has room for it, and a client that dropped a stream without
	// cancelling it never makes room. Every request still unflushed then is marked stalled, and neither
	// this nor a FixedStep server tick waits on it again until its write completes.
	void FinishWrites();

protected:
	void Initialize();
	void Deinitialize();
	void Reinitialize();
	void TickInternal();

	void ActivateService(const FName& ServiceName, UObject* Object)
	{
		if (!Services.Contains(ServiceName) && Object->Implements<UTempoServiceProvider>() && !Server.IsValid())
		{
			// That service has not been registered, but we haven't started the server yet.
			// Maybe this object just tried to activate very early in engine initialization, and we can register it early?
			Cast<ITempoServiceProvider>(Object)->RegisterServices(*this);
		}
		for (const auto& RequestManager : RequestManagers)
		{
			if (RequestManager.Value->GetServiceName() == ServiceName)
			{
				RequestManager.Value->Activate(Object);
			}
		}
	}

	void DeactivateService(const FName& ServiceName)
	{
		for (const auto& RequestManager : RequestManagers)
		{
			if (RequestManager.Value->GetServiceName() == ServiceName)
			{
				RequestManager.Value->Deactivate();
			}
		}
	}

	// Credit: https://stackoverflow.com/a/44065093
	template <class...>
	struct False : std::bool_constant<false> { };

	// Zero-Handler case.
	template <class AsyncServiceType>
	static void RegisterHandlers(AsyncServiceType* Service)
	{
		static_assert(False<AsyncServiceType>{}, "RegisterHandlers must be called with at least one handler");
	}

	// One-Handler case.
	template <class AsyncServiceType, class HandlerType>
	void RegisterHandlers(const FName& ServiceName, AsyncServiceType* Service, HandlerType& Handler)
	{
		const int32 Tag = TagAllocator++;
		Handler.Init(Service);
		RequestManagers.Emplace(Tag, new TRequestManager<HandlerType>(Tag, ServiceName, Service, MakeShared<HandlerType>(MoveTemp(Handler))));
	}

	// Recursively register the handlers.
	template <class AsyncServiceType, class FirstHandlerType, class... RemainingHandlerTypes>
	void RegisterHandlers(const FName& ServiceName, AsyncServiceType* Service, FirstHandlerType& FirstHandler, RemainingHandlerTypes&... RemainingHandlers)
	{
		RegisterHandlers<AsyncServiceType, FirstHandlerType>(ServiceName, Service, FirstHandler);
		RegisterHandlers<AsyncServiceType, RemainingHandlerTypes...>(ServiceName, Service, RemainingHandlers...);
	}

	void HandleEventForTag(int32 Tag, bool bOk);

	// Closes the manager for Tag and releases it, destroying it here (see FRequestManager::Close).
	void RemoveRequestManager(int32 Tag);

	bool bIsInitialized = false;

	bool ShouldHoldGameFrameOnlyRequests() const;

	TArray<int32> HeldRequestTags;

	// Events FinishWrites set aside, in the order they arrived.
	TArray<TPair<int32, bool>> DeferredEvents;
	void HandleDeferredEvents();

	// The streaming requests' write and finish events the stream thread handed to the game thread.
	TQueue<TPair<int32, bool>, EQueueMode::Mpsc> StreamEvents;
	void HandleStreamEvents();

	// Wakes a game thread waiting on CompletionQueue when the stream thread hands it an event: set to go off at
	// once, with StreamWakeTag as its tag. bStreamWakePending is set while it is set or its event is still in
	// the queue, and only the game thread clears it, once it has taken that event, so the alarm is never set
	// twice at once. Deinitialize leaves it set before it shuts CompletionQueue down, so it is never set after.
	TUniquePtr<grpc::Alarm> StreamWakeAlarm;
	std::atomic<bool> bStreamWakePending{false};
	int32 StreamWakeTag = INDEX_NONE;
	// Whether Tag is StreamWakeAlarm's, which this then handles.
	bool HandleStreamWake(const int32* Tag);

	// Requests whose write or finish outlasted Tempo.WriteStallTimeoutMs, which HasUnflushedWork ignores
	// until their next event. Under StalledTagsMutex: the stream thread clears a stream's for a write
	// completion it handles itself, which the game thread never sees.
	TSet<int32> StalledTags;
	mutable FCriticalSection StalledTagsMutex;
	static double GetWriteStallTimeoutSeconds();
	void MarkStalledWrites();

	// The game world the server pumps from, whose ATempoWorldSettings decides whether a GameFrameOnly
	// request must wait.
	TWeakObjectPtr<UWorld> GameWorld;

	int32 TagAllocator = 0;
	TMap<int32, TSharedPtr<FRequestManager>> RequestManagers;
	TMap<FName, TUniquePtr<grpc::Service>> Services;

	TUniquePtr<grpc::Server> Server;
	TUniquePtr<grpc::ServerCompletionQueue> CompletionQueue;

	// The streaming requests' writes and finishes complete here, on a thread of their own, so a stream with
	// queued responses writes the next as soon as the last is written, even while the game thread runs a step.
	TUniquePtr<grpc::CompletionQueue> StreamCompletionQueue;
	TUniquePtr<FThread> StreamThread;

	// The Unix domain socket this server bound, to remove on shutdown. Empty for the Tcp transport.
	FString BoundSocketPath;

	FDelegateHandle OnPostEngineInitHandle;
	FDelegateHandle OnPostWorldInitializationHandle;
	FDelegateHandle OnWorldBeginPlayHandle;
	FDelegateHandle OnPreWorldFinishDestroyHandle;
	FDelegateHandle OnMovieSceneSequenceTickHandle;
};
