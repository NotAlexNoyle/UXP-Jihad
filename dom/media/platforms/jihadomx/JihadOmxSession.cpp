/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadOmxSession.h"

#include <errno.h>
#include <string.h>
#include <time.h>

namespace mozilla {
namespace jihadomx {

static const char kComponent[] = "OMX.qcom.video.decoder.avc";
// Its other half, for calls (T-788).
static const char kEncoder[] = "OMX.qcom.video.encoder.avc";
// Pictures between two key pictures when nobody asks: more than an hour's.
static const OMX_U32 kEncoderDeltas = 200000;

// The longest any one wait on the component lasts, in milliseconds. (The
// open has one limit for all its waits, given by the caller.)
static const int kReconfigureWaitMs = 2000;
static const int kFlushWaitMs = 1500;
static const int kCloseWaitMs = 800;

template<typename T>
static void
InitParam(T& aParam)
{
  memset(&aParam, 0, sizeof(T));
  aParam.nSize = sizeof(T);
  aParam.nVersion.s.nVersionMajor = 1;
  aParam.nVersion.s.nVersionMinor = 1;
  aParam.nVersion.s.nRevision = 2;
  aParam.nVersion.s.nStep = 0;
}

// The sessions that are open, by the number their component was given in
// place of their address. One video holds the hardware at a time, so one
// entry is the rule. A session left behind with a component that never
// answered keeps its entry.
static pthread_mutex_t sLiveLock = PTHREAD_MUTEX_INITIALIZER;
static const uint32_t kMaxLive = 8;
static struct
{
  uintptr_t mId;
  Session* mSession;
} sLive[kMaxLive];
static uintptr_t sLastId = 0;

// 0 when the table is full.
static uintptr_t
RegisterLive(Session* aSession)
{
  uintptr_t id = 0;
  pthread_mutex_lock(&sLiveLock);
  for (uint32_t i = 0; i < kMaxLive; i++) {
    if (!sLive[i].mId) {
      if (++sLastId == 0) {
        ++sLastId;
      }
      id = sLastId;
      sLive[i].mId = id;
      sLive[i].mSession = aSession;
      break;
    }
  }
  pthread_mutex_unlock(&sLiveLock);
  return id;
}

// Returns once no callback is inside the session and none can enter it.
static void
UnregisterLive(uintptr_t aId)
{
  pthread_mutex_lock(&sLiveLock);
  for (uint32_t i = 0; i < kMaxLive; i++) {
    if (sLive[i].mId == aId) {
      sLive[i].mId = 0;
      sLive[i].mSession = nullptr;
    }
  }
  pthread_mutex_unlock(&sLiveLock);
}

/* static */ Session*
Session::EnterCallback(OMX_PTR aAppData)
{
  const uintptr_t id = reinterpret_cast<uintptr_t>(aAppData);
  pthread_mutex_lock(&sLiveLock);
  for (uint32_t i = 0; id && i < kMaxLive; i++) {
    if (sLive[i].mId == id) {
      return sLive[i].mSession;
    }
  }
  pthread_mutex_unlock(&sLiveLock);
  return nullptr;
}

/* static */ void
Session::LeaveCallback()
{
  pthread_mutex_unlock(&sLiveLock);
}

class Session::Busy final
{
public:
  Busy(Session* aSession, const char* aWhat)
    : mSession(aSession)
  {
    mSession->Lock();
    mSession->mBusySinceMs = NowMs();
    mSession->mBusyWhat = aWhat;
    mSession->Unlock();
  }
  ~Busy()
  {
    mSession->Lock();
    mSession->mBusySinceMs = 0;
    mSession->Unlock();
  }

private:
  Session* mSession;
};

OMX_ERRORTYPE
Session::Command(OMX_COMMANDTYPE aCommand, OMX_U32 aParam, const char* aWhat)
{
  Busy busy(this, aWhat);
  return OMX_SendCommand(mHandle, aCommand, aParam, nullptr);
}

OMX_ERRORTYPE
Session::GetParam(OMX_INDEXTYPE aIndex, OMX_PTR aParam)
{
  Busy busy(this, "OMX_GetParameter");
  return OMX_GetParameter(mHandle, aIndex, aParam);
}

OMX_ERRORTYPE
Session::SetParam(OMX_INDEXTYPE aIndex, OMX_PTR aParam)
{
  Busy busy(this, "OMX_SetParameter");
  return OMX_SetParameter(mHandle, aIndex, aParam);
}

OMX_ERRORTYPE
Session::Allocate(OMX_BUFFERHEADERTYPE** aHeader, OMX_U32 aPort,
                  OMX_U32 aBytes)
{
  Busy busy(this, "OMX_AllocateBuffer");
  return OMX_AllocateBuffer(mHandle, aHeader, aPort, nullptr, aBytes);
}

OMX_ERRORTYPE
Session::Free(OMX_U32 aPort, OMX_BUFFERHEADERTYPE* aHeader)
{
  Busy busy(this, "OMX_FreeBuffer");
  return OMX_FreeBuffer(mHandle, aPort, aHeader);
}

OMX_ERRORTYPE
Session::Fill(OMX_BUFFERHEADERTYPE* aHeader)
{
  Busy busy(this, "OMX_FillThisBuffer");
  return OMX_FillThisBuffer(mHandle, aHeader);
}

OMX_ERRORTYPE
Session::Empty(OMX_BUFFERHEADERTYPE* aHeader)
{
  Busy busy(this, "OMX_EmptyThisBuffer");
  return OMX_EmptyThisBuffer(mHandle, aHeader);
}

Session::Session()
{
  pthread_mutex_init(&mLock, nullptr);
  // The waits are timed on the monotonic clock: a change of the wall clock
  // must not stretch or cut them.
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&mCond, &attr);
  pthread_condattr_destroy(&attr);
  ResetState();
}

Session::~Session()
{
  pthread_cond_destroy(&mCond);
  pthread_mutex_destroy(&mLock);
}

// With the lock held, or before any callback can come.
void
Session::ResetState()
{
  mHandle = nullptr;
  mPhase = 0;
  mBroken = false;
  mEncoder = false;
  mInBufferSize = 0;
  mNumIn = 0;
  mNumOut = 0;
  mNumInFree = 0;
  mNumOutDone = 0;
  memset(mIn, 0, sizeof(mIn));
  memset(mOut, 0, sizeof(mOut));
  memset(mOutWithUs, 0, sizeof(mOutWithUs));
  memset(mStateDone, 0, sizeof(mStateDone));
  mPortDisableDone = 0;
  mPortEnableDone = 0;
  mFlushDone = 0;
  mPortChanged = false;
  mDisabling = false;
  mErrors = 0;
  mLastError = 0;
  mEosEventAtMs = 0;
  mBusySinceMs = 0;
  mBusyWhat = "";
  mStrayBuffers = 0;
}

bool
Session::WaitUntilLocked(int64_t aDeadlineMs)
{
  struct timespec ts;
  ts.tv_sec = time_t(aDeadlineMs / 1000);
  ts.tv_nsec = long(aDeadlineMs % 1000) * 1000000L;
  return pthread_cond_timedwait(&mCond, &mLock, &ts) != ETIMEDOUT;
}

bool
Session::WaitCounter(const uint32_t* aCounter, uint32_t aWant, int aMs,
                     bool aStopOnError)
{
  return WaitCounterUntil(aCounter, aWant, NowMs() + aMs, aStopOnError);
}

bool
Session::WaitCounterUntil(const uint32_t* aCounter, uint32_t aWant,
                          int64_t aDeadlineMs, bool aStopOnError)
{
  Lock();
  const uint32_t errorsBefore = mErrors;
  while (*aCounter < aWant) {
    if (aStopOnError && mErrors != errorsBefore) {
      break;
    }
    if (!WaitUntilLocked(aDeadlineMs) && NowMs() >= aDeadlineMs) {
      break;
    }
  }
  const bool reached = *aCounter >= aWant;
  Unlock();
  return reached;
}

// The component's threads. Nothing is done here but to write the event down
// and wake the worker. A callback whose number names no open session is
// dropped (EnterCallback). A buffer that is not one of this session's, or
// that this session already holds, is dropped too. The lines for the log are
// written after the locks are let go, so that a slow stderr holds nobody.
/* static */ OMX_ERRORTYPE
Session::OnEvent(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                 OMX_EVENTTYPE aEvent, OMX_U32 aData1, OMX_U32 aData2,
                 OMX_PTR aEventData)
{
  Session* self = EnterCallback(aAppData);
  if (!self) {
    return OMX_ErrorNone;
  }
  self->Lock();
  if (aEvent == OMX_EventCmdComplete) {
    if (aData1 == OMX_CommandStateSet && aData2 < 8) {
      self->mStateDone[aData2]++;
    } else if (aData1 == OMX_CommandPortDisable) {
      self->mPortDisableDone++;
    } else if (aData1 == OMX_CommandPortEnable) {
      self->mPortEnableDone++;
    } else if (aData1 == OMX_CommandFlush) {
      self->mFlushDone++;
    }
  } else if (aEvent == OMX_EventPortSettingsChanged) {
    if (aData1 == self->mOutPort &&
        (aData2 == 0 || aData2 == OMX_IndexParamPortDefinition)) {
      self->mPortChanged = true;
    }
  } else if (aEvent == OMX_EventBufferFlag) {
    if ((aData2 & OMX_BUFFERFLAG_EOS) && !self->mEosEventAtMs) {
      self->mEosEventAtMs = NowMs();
    }
  } else if (aEvent == OMX_EventError) {
    self->mErrors++;
    self->mLastError = uint32_t(aData1);
  }
  self->NotifyLocked();
  self->Unlock();
  LeaveCallback();
  if (aEvent == OMX_EventPortSettingsChanged) {
    Log("event: port settings changed (port %lu, 0x%lx)",
        (unsigned long)aData1, (unsigned long)aData2);
  } else if (aEvent == OMX_EventError) {
    Log("event: error 0x%lx (%lu)", (unsigned long)aData1,
        (unsigned long)aData2);
  }
  return OMX_ErrorNone;
}

/* static */ OMX_ERRORTYPE
Session::OnEmptyDone(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                     OMX_BUFFERHEADERTYPE* aBuffer)
{
  Session* self = EnterCallback(aAppData);
  if (!self) {
    return OMX_ErrorNone;
  }
  self->Lock();
  bool ours = false;
  for (uint32_t i = 0; i < self->mNumIn; i++) {
    if (self->mIn[i] == aBuffer) {
      ours = true;
      break;
    }
  }
  for (uint32_t i = 0; ours && i < self->mNumInFree; i++) {
    if (self->mInFree[i] == aBuffer) {
      ours = false;
    }
  }
  if (ours && self->mNumInFree < kMaxBuffers) {
    self->mInFree[self->mNumInFree++] = aBuffer;
  }
  const bool firstStray = !ours && self->mStrayBuffers++ == 0;
  self->NotifyLocked();
  self->Unlock();
  LeaveCallback();
  if (firstStray) {
    Log("an input buffer came back that is not this session's or is held "
        "already: dropped (logged once a session)");
  }
  return OMX_ErrorNone;
}

/* static */ OMX_ERRORTYPE
Session::OnFillDone(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                    OMX_BUFFERHEADERTYPE* aBuffer)
{
  Session* self = EnterCallback(aAppData);
  if (!self) {
    return OMX_ErrorNone;
  }
  self->Lock();
  bool ours = false;
  for (uint32_t i = 0; i < self->mNumOut; i++) {
    if (self->mOut[i] && self->mOut[i] == aBuffer) {
      // A buffer this session holds already cannot come back.
      if (!self->mOutWithUs[i]) {
        self->mOutWithUs[i] = true;
        ours = true;
      }
      break;
    }
  }
  if (ours && self->mNumOutDone < kMaxBuffers) {
    self->mOutDone[self->mNumOutDone++] = aBuffer;
  }
  const bool firstStray = !ours && self->mStrayBuffers++ == 0;
  self->NotifyLocked();
  self->Unlock();
  LeaveCallback();
  if (firstStray) {
    Log("an output buffer came back that is not this session's or is held "
        "already: dropped (logged once a session)");
  }
  return OMX_ErrorNone;
}

void
Session::TestRaiseError()
{
  if (!mHandle) {
    return;
  }
  OnEvent(mHandle, reinterpret_cast<OMX_PTR>(mCallbackId), OMX_EventError,
          OMX_U32(OMX_ErrorHardware), 0, nullptr);
}

void
Session::ReadGeometry(const OMX_PARAM_PORTDEFINITIONTYPE& aOut)
{
  mGeometry.mFrameWidth = aOut.format.video.nFrameWidth;
  mGeometry.mFrameHeight = aOut.format.video.nFrameHeight;
  mGeometry.mStride = aOut.format.video.nStride;
  mGeometry.mSliceHeight = aOut.format.video.nSliceHeight;
  mGeometry.mBufferSize = aOut.nBufferSize;
  mGeometry.mBufferCount = aOut.nBufferCountActual;
  mGeometry.mColorFormat = uint32_t(aOut.format.video.eColorFormat);
}

bool
Session::OpenComponent(const char* aName, int64_t aT0)
{
  if (mHandle) {
    Log("open: already open");
    return false;
  }
  mReadyGeneration = ReadyGeneration();
  mCore = LoadCore();
  if (!mCore) {
    return false;
  }
  Lock();
  ResetState();
  Unlock();

  // The component gets a number, not this session's address (see the header).
  mCallbackId = RegisterLive(this);
  if (!mCallbackId) {
    Log("open: %u sessions are open or left behind already", kMaxLive);
    return false;
  }
  static OMX_CALLBACKTYPE sCallbacks = { OnEvent, OnEmptyDone, OnFillDone };
  OMX_HANDLETYPE handle = nullptr;
  OMX_ERRORTYPE r;
  {
    Busy busy(this, "OMX_GetHandle");
    if (mTestOpenHangMs) {
      // Test only (see SetTestHooks): a call that does not return for a
      // while. No more than a minute, whatever the pref says.
      const uint32_t hangMs = mTestOpenHangMs < 60000 ? mTestOpenHangMs : 60000;
      Log("test: the open stays inside OMX_GetHandle for %u ms "
          "(media.jihad-omx.test.open-hang-ms)", hangMs);
      struct timespec ts;
      ts.tv_sec = time_t(hangMs / 1000);
      ts.tv_nsec = long(hangMs % 1000) * 1000000L;
      while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
      }
    }
    if (mTestOpenFail) {
      Log("test: OMX_GetHandle is made to fail "
          "(media.jihad-omx.test.open-fail)");
      r = OMX_ErrorInsufficientResources;
    } else {
      r = mCore->mGetHandle(&handle, const_cast<char*>(aName),
                            reinterpret_cast<OMX_PTR>(mCallbackId),
                            &sCallbacks);
    }
  }
  if (r != OMX_ErrorNone || !handle) {
    Log("open: OMX_GetHandle %s failed: 0x%x, %lld ms", aName, unsigned(r),
        (long long)(NowMs() - aT0));
    UnregisterLive(mCallbackId);
    mCallbackId = 0;
    return false;
  }
  mHandle = handle;

  OMX_PORT_PARAM_TYPE ports;
  InitParam(ports);
  if (GetParam(OMX_IndexParamVideoInit, &ports) ==
      OMX_ErrorNone) {
    mInPort = ports.nStartPortNumber;
    mOutPort = mInPort + 1;
  }
  return true;
}

bool
Session::Open(uint32_t aWidth, uint32_t aHeight, int aBudgetMs)
{
  const int64_t t0 = NowMs();
  if (!OpenComponent(kComponent, t0)) {
    return false;
  }
  const int64_t handleMs = NowMs() - t0;
  OMX_ERRORTYPE r;

  // The input port: the stream's size, the height in whole macroblocks as the
  // probe gives it.
  OMX_PARAM_PORTDEFINITIONTYPE in;
  OMX_PARAM_PORTDEFINITIONTYPE out;
  InitParam(in);
  InitParam(out);
  in.nPortIndex = mInPort;
  out.nPortIndex = mOutPort;
  r = GetParam(OMX_IndexParamPortDefinition, &in);
  if (r != OMX_ErrorNone) {
    Log("open: the input port's definition not read: 0x%x", unsigned(r));
    MarkBroken();
    Close();
    return false;
  }
  in.format.video.nFrameWidth = aWidth;
  in.format.video.nFrameHeight = (aHeight + 15) & ~15u;
  in.format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
  r = SetParam(OMX_IndexParamPortDefinition, &in);
  if (r != OMX_ErrorNone) {
    Log("open: the input port refused %ux%u AVC: 0x%x", aWidth, aHeight,
        unsigned(r));
    MarkBroken();
    Close();
    return false;
  }
  GetParam(OMX_IndexParamPortDefinition, &in);

  // The output port's size. This component refuses it here with 0x80001005
  // (Flash's trace shows the same) and takes the size from the stream's
  // headers later. The answer is logged and not acted on.
  GetParam(OMX_IndexParamPortDefinition, &out);
  out.format.video.nFrameWidth = aWidth;
  out.format.video.nFrameHeight = aHeight;
  const OMX_ERRORTYPE outSet =
    SetParam(OMX_IndexParamPortDefinition, &out);

  // The colour format is left alone. The component has one output, NV12 in
  // tiles of 64 x 32 (0x7FA30C03). Asking for linear NV12 (0x15) was tried on
  // the device: SetParameter answers 0x80001019, the pictures stay tiled, and
  // the port then REPORTS 0x15 all the same. So nothing is asked and the
  // port's colour format is logged and never acted on.
  r = GetParam(OMX_IndexParamPortDefinition, &out);
  if (r != OMX_ErrorNone) {
    Log("open: the output port's definition not read: 0x%x", unsigned(r));
    MarkBroken();
    Close();
    return false;
  }
  ReadGeometry(out);
  Log("open: handle in %lld ms; input %lu buffers of %lu B; output %lu "
      "buffers of %lu B, %ux%u stride %d slice %u, colour format 0x%x; the "
      "output size set: 0x%x",
      (long long)handleMs, (unsigned long)in.nBufferCountActual,
      (unsigned long)in.nBufferSize, (unsigned long)out.nBufferCountActual,
      (unsigned long)out.nBufferSize, mGeometry.mFrameWidth,
      mGeometry.mFrameHeight, mGeometry.mStride, mGeometry.mSliceHeight,
      mGeometry.mColorFormat, unsigned(outSet));
  return Start(in, out, t0, aBudgetMs);
}

bool
Session::Start(const OMX_PARAM_PORTDEFINITIONTYPE& aIn,
               const OMX_PARAM_PORTDEFINITIONTYPE& aOut, int64_t aT0,
               int aBudgetMs)
{
  const int64_t deadline = aT0 + aBudgetMs;
  OMX_ERRORTYPE r;
  const uint32_t numIn = aIn.nBufferCountActual;
  const uint32_t numOut = aOut.nBufferCountActual;
  if (!numIn || !numOut || numIn > kMaxBuffers || numOut > kMaxBuffers) {
    Log("open: buffer counts out of range (%u in, %u out)", numIn, numOut);
    MarkBroken();
    Close();
    return false;
  }
  mInBufferSize = aIn.nBufferSize;

  // To Idle: the command, then the buffers, then the wait (the component
  // reaches Idle once every buffer is allocated).
  r = Command(OMX_CommandStateSet, OMX_StateIdle, "OMX_SendCommand(Idle)");
  if (r != OMX_ErrorNone) {
    Log("open: the Idle command failed: 0x%x", unsigned(r));
    MarkBroken();
    Close();
    return false;
  }
  mPhase = 1;
  for (uint32_t i = 0; i < numIn; i++) {
    OMX_BUFFERHEADERTYPE* header = nullptr;
    r = Allocate(&header, mInPort, aIn.nBufferSize);
    if (r != OMX_ErrorNone) {
      Log("open: AllocateBuffer input %u failed: 0x%x", i, unsigned(r));
      MarkBroken();
      Close();
      return false;
    }
    Lock();
    mIn[i] = header;
    mNumIn = i + 1;
    Unlock();
  }
  for (uint32_t i = 0; i < numOut; i++) {
    OMX_BUFFERHEADERTYPE* header = nullptr;
    r = Allocate(&header, mOutPort, aOut.nBufferSize);
    if (r != OMX_ErrorNone) {
      Log("open: AllocateBuffer output %u failed: 0x%x", i, unsigned(r));
      MarkBroken();
      Close();
      return false;
    }
    Lock();
    mOut[i] = header;
    mOutWithUs[i] = true;
    mNumOut = i + 1;
    Unlock();
  }
  const int64_t buffersMs = NowMs() - aT0;
  // The two waits share what is left of the open's one time limit.
  if (!WaitCounterUntil(&mStateDone[OMX_StateIdle], 1, deadline, true)) {
    Log("open: no Idle within the open's %d ms (%lld ms gone, last error "
        "0x%x)", aBudgetMs, (long long)(NowMs() - aT0), mLastError);
    MarkBroken();
    Close();
    return false;
  }
  const int64_t idleMs = NowMs() - aT0;
  r = Command(OMX_CommandStateSet, OMX_StateExecuting,
              "OMX_SendCommand(Executing)");
  if (r != OMX_ErrorNone ||
      !WaitCounterUntil(&mStateDone[OMX_StateExecuting], 1, deadline, true)) {
    Log("open: no Executing within the open's %d ms (%lld ms gone, command "
        "0x%x, last error 0x%x)", aBudgetMs, (long long)(NowMs() - aT0),
        unsigned(r), mLastError);
    MarkBroken();
    Close();
    return false;
  }
  mPhase = 2;

  // Every input buffer is free. Every output buffer goes to the component.
  Lock();
  for (uint32_t i = 0; i < mNumIn; i++) {
    mInFree[mNumInFree++] = mIn[i];
  }
  Unlock();
  for (uint32_t i = 0; i < numOut; i++) {
    Lock();
    mOutWithUs[i] = false;
    OMX_BUFFERHEADERTYPE* header = mOut[i];
    Unlock();
    r = Fill(header);
    if (r != OMX_ErrorNone) {
      Log("open: FillThisBuffer %u failed: 0x%x", i, unsigned(r));
      MarkBroken();
      Close();
      return false;
    }
  }
  Log("open: executing, %lld ms in all (the buffers at %lld, idle at %lld)",
      (long long)(NowMs() - aT0), (long long)buffersMs, (long long)idleMs);
  return true;
}

bool
Session::OpenEncoder(const EncoderSettings& aSettings, int aBudgetMs)
{
  const int64_t t0 = NowMs();
  if (!OpenComponent(kEncoder, t0)) {
    return false;
  }
  mEncoder = true;
  const int64_t handleMs = NowMs() - t0;

  OMX_PARAM_PORTDEFINITIONTYPE in;
  OMX_PARAM_PORTDEFINITIONTYPE out;
  InitParam(in);
  InitParam(out);
  in.nPortIndex = mInPort;
  out.nPortIndex = mOutPort;
  OMX_ERRORTYPE r = GetParam(OMX_IndexParamPortDefinition, &in);
  if (r == OMX_ErrorNone) {
    in.format.video.nFrameWidth = aSettings.mWidth;
    in.format.video.nFrameHeight = aSettings.mHeight;
    in.format.video.nStride = OMX_S32(aSettings.mWidth);
    in.format.video.nSliceHeight = aSettings.mHeight;
    in.format.video.xFramerate = aSettings.mFramerate << 16;
    r = SetParam(OMX_IndexParamPortDefinition, &in);
  }
  if (r == OMX_ErrorNone) {
    r = GetParam(OMX_IndexParamPortDefinition, &out);
  }
  if (r == OMX_ErrorNone) {
    out.format.video.nFrameWidth = aSettings.mWidth;
    out.format.video.nFrameHeight = aSettings.mHeight;
    out.format.video.nBitrate = aSettings.mBitrate;
    out.format.video.xFramerate = aSettings.mFramerate << 16;
    out.format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
    r = SetParam(OMX_IndexParamPortDefinition, &out);
  }
  if (r != OMX_ErrorNone) {
    Log("encoder: %ux%u refused: 0x%x", aSettings.mWidth, aSettings.mHeight,
        unsigned(r));
    MarkBroken();
    Close();
    return false;
  }

  // What follows is asked for. A refusal is logged, and the stream is then
  // what the component makes of it.
  OMX_VIDEO_PARAM_BITRATETYPE rate;
  InitParam(rate);
  rate.nPortIndex = mOutPort;
  rate.eControlRate = OMX_Video_ControlRateVariable;
  rate.nTargetBitrate = aSettings.mBitrate;
  const OMX_ERRORTYPE rateSet = SetParam(OMX_IndexParamVideoBitrate, &rate);
  // Key pictures by the clock cost a call its evenness: one is ten times the
  // others' size. Who needs one asks for it.
  OMX_VIDEO_PARAM_AVCTYPE avc;
  InitParam(avc);
  avc.nPortIndex = mOutPort;
  OMX_ERRORTYPE avcSet = GetParam(OMX_IndexParamVideoAvc, &avc);
  if (avcSet == OMX_ErrorNone) {
    avc.nPFrames = kEncoderDeltas;
    avc.nBFrames = 0;
    avcSet = SetParam(OMX_IndexParamVideoAvc, &avc);
  }

  GetParam(OMX_IndexParamPortDefinition, &in);
  r = GetParam(OMX_IndexParamPortDefinition, &out);
  Log("encoder: handle in %lld ms; %ux%u, %u a second, %u kbit/s (0x%x), key "
      "pictures when asked (0x%x); input %lu buffers of %lu B; output %lu of "
      "%lu B", (long long)handleMs, aSettings.mWidth, aSettings.mHeight,
      aSettings.mFramerate, aSettings.mBitrate / 1000, unsigned(rateSet),
      unsigned(avcSet), (unsigned long)in.nBufferCountActual,
      (unsigned long)in.nBufferSize, (unsigned long)out.nBufferCountActual,
      (unsigned long)out.nBufferSize);
  if (r != OMX_ErrorNone) {
    MarkBroken();
    Close();
    return false;
  }
  return Start(in, out, t0, aBudgetMs);
}

OMX_ERRORTYPE
Session::SetConfig(OMX_INDEXTYPE aIndex, OMX_PTR aConfig)
{
  Busy busy(this, "OMX_SetConfig");
  return OMX_SetConfig(mHandle, aIndex, aConfig);
}

OMX_ERRORTYPE
Session::SetBitrate(uint32_t aBitsPerSecond)
{
  OMX_VIDEO_CONFIG_BITRATETYPE config;
  InitParam(config);
  config.nPortIndex = mOutPort;
  config.nEncodeBitrate = aBitsPerSecond;
  return SetConfig(OMX_IndexConfigVideoBitrate, &config);
}

OMX_ERRORTYPE
Session::SetFramerate(uint32_t aPerSecond)
{
  OMX_CONFIG_FRAMERATETYPE config;
  InitParam(config);
  config.nPortIndex = mOutPort;
  config.xEncodeFramerate = aPerSecond << 16;
  return SetConfig(OMX_IndexConfigVideoFramerate, &config);
}

OMX_ERRORTYPE
Session::AskKeyPicture()
{
  OMX_CONFIG_INTRAREFRESHVOPTYPE config;
  InitParam(config);
  config.nPortIndex = mOutPort;
  config.IntraRefreshVOP = OMX_TRUE;
  return SetConfig(OMX_IndexConfigVideoIntraVOPRefresh, &config);
}

void
Session::Close()
{
  if (!mHandle) {
    return;
  }
  const int64_t t0 = NowMs();
  bool walked = !mBroken;
  const bool ran = mPhase == 2;
  OMX_ERRORTYPE r;

  // The way down, as long as the component answers: both ports flushed (the
  // Flash player's order), Idle, then Loaded with every buffer freed (the
  // probe's order). The first step that does not answer in time ends the
  // walk: the handle is then freed as it is, which makes the component drop
  // its buffers and its driver by itself.
  if (walked && mPhase == 2) {
    Lock();
    const uint32_t flushBefore = mFlushDone;
    const uint32_t idleBefore = mStateDone[OMX_StateIdle];
    Unlock();
    r = Command(OMX_CommandFlush, OMX_ALL, "OMX_SendCommand(Flush)");
    if (r != OMX_ErrorNone ||
        !WaitCounter(&mFlushDone, flushBefore + 2, kCloseWaitMs, false)) {
      Log("close: the flush did not finish in %d ms (command 0x%x)",
          kCloseWaitMs, unsigned(r));
      walked = false;
    }
    if (walked) {
      r = Command(OMX_CommandStateSet, OMX_StateIdle, "OMX_SendCommand(Idle)");
      if (r != OMX_ErrorNone ||
          !WaitCounter(&mStateDone[OMX_StateIdle], idleBefore + 1,
                       kCloseWaitMs, false)) {
        Log("close: no Idle in %d ms (command 0x%x)", kCloseWaitMs,
            unsigned(r));
        walked = false;
      }
    }
  }
  if (walked && mPhase >= 1) {
    Lock();
    const uint32_t loadedBefore = mStateDone[OMX_StateLoaded];
    Unlock();
    r = Command(OMX_CommandStateSet, OMX_StateLoaded,
                "OMX_SendCommand(Loaded)");
    if (r != OMX_ErrorNone) {
      Log("close: the Loaded command failed: 0x%x", unsigned(r));
      walked = false;
    } else {
      for (uint32_t i = 0; i < mNumIn; i++) {
        if (mIn[i]) {
          Free(mInPort, mIn[i]);
        }
      }
      for (uint32_t i = 0; i < mNumOut; i++) {
        if (mOut[i]) {
          Free(mOutPort, mOut[i]);
        }
      }
      if (!WaitCounter(&mStateDone[OMX_StateLoaded], loadedBefore + 1,
                       kCloseWaitMs, false)) {
        Log("close: no Loaded in %d ms", kCloseWaitMs);
        walked = false;
      }
    }
  }
  const int64_t walkMs = NowMs() - t0;
  if (mEncoder) {
    // (The kept node is the decoder's.)
  } else if (!walked) {
    DropReady();
  } else if (ran) {
    KeepReady(mKeepReadyMs, mReadyGeneration);
  }
  {
    Busy busy(this, "OMX_FreeHandle");
    r = mCore->mFreeHandle(mHandle);
  }
  Log("close: %s, OMX_FreeHandle 0x%x, %lld ms (%lld ms before the handle)",
      walked ? "states walked down" : "handle freed as it was", unsigned(r),
      (long long)(NowMs() - t0), (long long)walkMs);
  // From here a callback of this component finds no session, also when
  // OMX_FreeHandle failed and its threads live on.
  UnregisterLive(mCallbackId);
  mCallbackId = 0;
  Lock();
  ResetState();
  Unlock();
}

bool
Session::Reconfigure()
{
  const int64_t t0 = NowMs();
  Lock();
  mDisabling = true;
  const uint32_t disabledBefore = mPortDisableDone;
  const uint32_t enabledBefore = mPortEnableDone;
  const uint32_t oldCount = mNumOut;
  Unlock();
  OMX_ERRORTYPE r = Command(OMX_CommandPortDisable, mOutPort,
                            "OMX_SendCommand(PortDisable)");
  if (r != OMX_ErrorNone) {
    Log("reconfigure: the port disable command failed: 0x%x", unsigned(r));
    return false;
  }

  // Atlas's rule, kept from the probe: after the event no output buffer goes
  // back to the component. Every one is freed: those held here at once, the
  // others as the component returns them. A buffer given back after the event
  // leaks the decoder's memory and the new buffers then cannot be allocated
  // above 320 rows.
  uint32_t freed = 0;
  const int64_t deadline = t0 + kReconfigureWaitMs;
  Lock();
  for (;;) {
    for (uint32_t i = 0; i < oldCount; i++) {
      if (mOut[i] && mOutWithUs[i]) {
        OMX_BUFFERHEADERTYPE* header = mOut[i];
        mOut[i] = nullptr;
        Unlock();
        r = Free(mOutPort, header);
        if (r != OMX_ErrorNone) {
          Log("reconfigure: FreeBuffer %u: 0x%x", i, unsigned(r));
        }
        freed++;
        Lock();
      }
    }
    if (freed >= oldCount) {
      break;
    }
    if (!WaitUntilLocked(deadline) && NowMs() >= deadline) {
      break;
    }
  }
  mNumOutDone = 0;
  Unlock();
  if (freed < oldCount) {
    Log("reconfigure: %u of %u output buffers came back in %d ms", freed,
        oldCount, kReconfigureWaitMs);
    return false;
  }
  if (!WaitCounter(&mPortDisableDone, disabledBefore + 1, kReconfigureWaitMs,
                   true)) {
    Log("reconfigure: the output port did not disable in %d ms",
        kReconfigureWaitMs);
    return false;
  }

  OMX_PARAM_PORTDEFINITIONTYPE out;
  InitParam(out);
  out.nPortIndex = mOutPort;
  r = GetParam(OMX_IndexParamPortDefinition, &out);
  if (r != OMX_ErrorNone) {
    Log("reconfigure: the output port's definition not read: 0x%x",
        unsigned(r));
    return false;
  }
  const uint32_t count = out.nBufferCountActual;
  if (!count || count > kMaxBuffers) {
    Log("reconfigure: %u output buffers asked for, out of range", count);
    return false;
  }
  // The definition set back as read, as the probe and Atlas's gst-omx do. A
  // refusal is logged and not acted on.
  r = SetParam(OMX_IndexParamPortDefinition, &out);
  if (r != OMX_ErrorNone) {
    Log("reconfigure: the output port's definition set back: 0x%x",
        unsigned(r));
  }
  ReadGeometry(out);
  Lock();
  mNumOut = 0;
  Unlock();
  r = Command(OMX_CommandPortEnable, mOutPort, "OMX_SendCommand(PortEnable)");
  if (r != OMX_ErrorNone) {
    Log("reconfigure: the port enable command failed: 0x%x", unsigned(r));
    return false;
  }
  for (uint32_t i = 0; i < count; i++) {
    OMX_BUFFERHEADERTYPE* header = nullptr;
    r = Allocate(&header, mOutPort, out.nBufferSize);
    if (r != OMX_ErrorNone) {
      Log("reconfigure: AllocateBuffer output %u of %u (%lu B) failed: 0x%x",
          i, count, (unsigned long)out.nBufferSize, unsigned(r));
      return false;
    }
    Lock();
    mOut[i] = header;
    mOutWithUs[i] = true;
    mNumOut = i + 1;
    Unlock();
  }
  if (!WaitCounter(&mPortEnableDone, enabledBefore + 1, kReconfigureWaitMs,
                   true)) {
    Log("reconfigure: the output port did not enable in %d ms",
        kReconfigureWaitMs);
    return false;
  }
  Lock();
  mDisabling = false;
  mPortChanged = false;
  mNumOutDone = 0;
  Unlock();
  for (uint32_t i = 0; i < count; i++) {
    Lock();
    mOutWithUs[i] = false;
    OMX_BUFFERHEADERTYPE* header = mOut[i];
    Unlock();
    r = Fill(header);
    if (r != OMX_ErrorNone) {
      Log("reconfigure: FillThisBuffer %u failed: 0x%x", i, unsigned(r));
      return false;
    }
  }
  Log("reconfigure: %ux%u stride %d slice %u, %u buffers of %u B, colour "
      "format 0x%x (%u of %u old buffers freed), %lld ms",
      mGeometry.mFrameWidth, mGeometry.mFrameHeight, mGeometry.mStride,
      mGeometry.mSliceHeight, mGeometry.mBufferCount, mGeometry.mBufferSize,
      mGeometry.mColorFormat, freed, oldCount, (long long)(NowMs() - t0));
  return true;
}

bool
Session::FlushPorts()
{
  Lock();
  const uint32_t before = mFlushDone;
  Unlock();
  const OMX_ERRORTYPE r =
    Command(OMX_CommandFlush, OMX_ALL, "OMX_SendCommand(Flush)");
  if (r != OMX_ErrorNone) {
    Log("flush: the command failed: 0x%x", unsigned(r));
    return false;
  }
  // One completion a port.
  if (!WaitCounter(&mFlushDone, before + 2, kFlushWaitMs, true)) {
    Log("flush: both ports not flushed in %d ms", kFlushWaitMs);
    return false;
  }
  return true;
}

OMX_ERRORTYPE
Session::SendInput(const uint8_t* aData, uint32_t aLength, int64_t aTimeUs,
                   uint32_t aFlags)
{
  OMX_BUFFERHEADERTYPE* buffer = TakeFreeInput();
  if (!buffer) {
    return OMX_ErrorNotReady;
  }
  if (aLength > buffer->nAllocLen) {
    PutBackInput(buffer);
    return OMX_ErrorOverflow;
  }
  if (aLength) {
    memcpy(buffer->pBuffer, aData, aLength);
  }
  return SendInputBuffer(buffer, aLength, aTimeUs, aFlags);
}

OMX_BUFFERHEADERTYPE*
Session::TakeFreeInput()
{
  OMX_BUFFERHEADERTYPE* buffer = nullptr;
  Lock();
  if (mNumInFree) {
    buffer = mInFree[--mNumInFree];
  }
  Unlock();
  return buffer;
}

void
Session::PutBackInput(OMX_BUFFERHEADERTYPE* aBuffer)
{
  Lock();
  mInFree[mNumInFree++] = aBuffer;
  Unlock();
}

OMX_ERRORTYPE
Session::SendInputBuffer(OMX_BUFFERHEADERTYPE* aBuffer, uint32_t aLength,
                         int64_t aTimeUs, uint32_t aFlags)
{
  aBuffer->nOffset = 0;
  aBuffer->nFilledLen = aLength;
  aBuffer->nFlags = aFlags;
  // Microseconds, the standard's unit, which is also the engine's.
  aBuffer->nTimeStamp = OMX_TICKS(aTimeUs);
  const OMX_ERRORTYPE r = Empty(aBuffer);
  if (r != OMX_ErrorNone) {
    PutBackInput(aBuffer);
  }
  return r;
}

OMX_BUFFERHEADERTYPE*
Session::TakeDoneOutput()
{
  OMX_BUFFERHEADERTYPE* buffer = nullptr;
  Lock();
  if (mNumOutDone) {
    buffer = mOutDone[0];
    mNumOutDone--;
    memmove(&mOutDone[0], &mOutDone[1],
            mNumOutDone * sizeof(OMX_BUFFERHEADERTYPE*));
  }
  Unlock();
  return buffer;
}

void
Session::GiveBack(OMX_BUFFERHEADERTYPE* aBuffer)
{
  Lock();
  // Atlas's rule: nothing goes back once the output port has changed.
  if (mPortChanged || mDisabling) {
    Unlock();
    return;
  }
  uint32_t index = kMaxBuffers;
  for (uint32_t i = 0; i < mNumOut; i++) {
    if (mOut[i] == aBuffer) {
      index = i;
      break;
    }
  }
  if (index == kMaxBuffers || !mOutWithUs[index]) {
    Unlock();
    return;
  }
  mOutWithUs[index] = false;
  Unlock();
  aBuffer->nFilledLen = 0;
  aBuffer->nFlags = 0;
  const OMX_ERRORTYPE r = Fill(aBuffer);
  if (r != OMX_ErrorNone) {
    Log("FillThisBuffer failed: 0x%x", unsigned(r));
    Lock();
    mOutWithUs[index] = true;
    mErrors++;
    mLastError = uint32_t(r);
    Unlock();
  }
}

void
Session::GiveBackAll()
{
  OMX_BUFFERHEADERTYPE* held[kMaxBuffers];
  uint32_t count = 0;
  Lock();
  mNumOutDone = 0;
  for (uint32_t i = 0; i < mNumOut; i++) {
    if (mOut[i] && mOutWithUs[i]) {
      held[count++] = mOut[i];
    }
  }
  Unlock();
  for (uint32_t i = 0; i < count; i++) {
    GiveBack(held[i]);
  }
}

} // namespace jihadomx
} // namespace mozilla
