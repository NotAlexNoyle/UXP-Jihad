/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if !defined(JihadOmxSession_h_)
#define JihadOmxSession_h_

// Jihad (T-695): one use of the TouchPad's AVC decoder component through
// OpenMAX IL, from OMX_GetHandle to OMX_FreeHandle. The order of calls is that
// of tools/device/omx-probe/omx-probe.c, which decodes on the device, and of
// the device's Flash player (docs/rounds/t584-2026-11-27/probe59-1-mochi-omx.txt).
//
// Threads. Every method that calls the component (Open, Close, Reconfigure,
// FlushPorts, SendInput, GiveBack, GiveBackAll) belongs to ONE thread, the
// decoder's worker. The component calls back on threads of its own: those
// callbacks only write down what happened, under the lock, and wake the
// waiter. They never call the component. Every wait has a time limit.
//
// Callbacks and the session's life. The component is not given the session's
// address. It is given a number, new at each Open, that a table in the .cpp
// maps to the session while the session is open. A callback that comes after
// the Close, or from the component of an earlier Open, finds no entry and
// does nothing, so it can never touch a session that was closed, opened
// again or freed.

#include <pthread.h>
#include <stdint.h>

#include "OMX_Component.h"
#include "OMX_Core.h"
#include "OMX_Video.h"

#include "JihadOmxCore.h"
#include "JihadOmxPicture.h"

namespace mozilla {
namespace jihadomx {

class Session final
{
public:
  // No port of this component has more buffers than this (it asks for 2 in,
  // and 18 then 9 out).
  static const uint32_t kMaxBuffers = 64;

  Session();
  ~Session();

  // The lock and its condition. The decoder's worker keeps its own requests
  // under the same lock so that one wait sees both a request and a callback.
  void Lock() { pthread_mutex_lock(&mLock); }
  void Unlock() { pthread_mutex_unlock(&mLock); }
  void NotifyLocked() { pthread_cond_broadcast(&mCond); }
  // Waits for a notification until aDeadlineMs (a NowMs() time). False when
  // the time is up.
  bool WaitUntilLocked(int64_t aDeadlineMs);

  // The component opened for a stream of aWidth x aHeight and taken to
  // Executing with its buffers, the output buffers handed to it. aBudgetMs
  // is ONE time limit for the whole open: the waits for Idle and Executing
  // end when it is used up, however it was shared between them. False on any
  // refusal or time limit. Whatever was made is then closed already.
  bool Open(uint32_t aWidth, uint32_t aHeight, int aBudgetMs);

  // Jihad (T-788): the same session around the device's H.264 encoder: NV12
  // pictures of one size go in, each with a time of its own, and come out as
  // Annex B, that time on them. A stream for a call: Baseline, a key picture
  // only at the start and when one is asked for. Measured on the device
  // (docs/rounds/t785-2026-12-27/w3, w5).
  struct EncoderSettings
  {
    uint32_t mWidth;
    uint32_t mHeight;
    uint32_t mFramerate;
    uint32_t mBitrate; // bits a second
  };
  bool OpenEncoder(const EncoderSettings& aSettings, int aBudgetMs);
  // Where the colours of a picture begin in an input buffer: after the
  // brightness, at the next 2048 bytes.
  static uint32_t EncoderColoursAt(uint32_t aWidth, uint32_t aHeight)
  {
    return (aWidth * aHeight + 2047) & ~2047u;
  }
  // While it runs, from the next picture on.
  OMX_ERRORTYPE SetBitrate(uint32_t aBitsPerSecond);
  OMX_ERRORTYPE SetFramerate(uint32_t aPerSecond);
  OMX_ERRORTYPE AskKeyPicture();

  // Everything given back and the handle freed. Does nothing when not open.
  void Close();

  bool IsOpen() const { return !!mHandle; }

  // After this the next Close frees the handle without walking the states
  // down. For a component that has stopped answering or reported an error.
  void MarkBroken() { mBroken = true; }

  // Test only (T-696, the media.jihad-omx.test.* prefs, read by the decoder's
  // worker). They stand in for a decoder that is dead or hangs, which the
  // device cannot be made to do at will, at the one place where the real
  // thing would show: the call that asks the core for the component. All
  // that follows is the module's own way through a failure.
  // SetTestHooks, before an Open: with aOpenHangMs the open first stays that
  // long inside that call (marked as inside it, like a call that does not
  // return). With aOpenFail the call then answers
  // OMX_ErrorInsufficientResources and the core is not asked.
  void SetTestHooks(bool aOpenFail, uint32_t aOpenHangMs)
  {
    mTestOpenFail = aOpenFail;
    mTestOpenHangMs = aOpenHangMs;
  }
  // How long the core is kept ready after a Close in good order (KeepReady).
  // Given once: a worker left behind may close after the prefs are gone.
  void SetKeepReadyMs(uint32_t aMs) { mKeepReadyMs = aMs; }
  // The component's error event (OMX_ErrorHardware) as the component would
  // send it: through the callback and its table. Does nothing when not open.
  void TestRaiseError();

  // The answer to OMX_EventPortSettingsChanged on the output port. False on
  // any refusal or time limit.
  bool Reconfigure();

  // OMX_CommandFlush on both ports, waited for. The output buffers come back
  // and stay here until GiveBackAll.
  bool FlushPorts();

  // aLength bytes copied into a free input buffer and handed to the
  // component. The caller has seen FreeInputsLocked() > 0.
  OMX_ERRORTYPE SendInput(const uint8_t* aData, uint32_t aLength,
                          int64_t aTimeUs, uint32_t aFlags);
  uint32_t InputBufferSize() const { return mInBufferSize; }
  // The same without the copy: a free input buffer (or null) for the caller
  // to write into, and then to send or to put back.
  OMX_BUFFERHEADERTYPE* TakeFreeInput();
  OMX_ERRORTYPE SendInputBuffer(OMX_BUFFERHEADERTYPE* aBuffer,
                                uint32_t aLength, int64_t aTimeUs,
                                uint32_t aFlags);
  void PutBackInput(OMX_BUFFERHEADERTYPE* aBuffer);

  // The next output buffer the component filled, oldest first, or null.
  OMX_BUFFERHEADERTYPE* TakeDoneOutput();
  // An output buffer back to the component. Not when the output port has
  // changed: the buffer then stays here for Reconfigure to free.
  void GiveBack(OMX_BUFFERHEADERTYPE* aBuffer);
  // Every output buffer held here back to the component.
  void GiveBackAll();

  // The output port as last read. For the log: the pictures' layout is not
  // taken from it (JihadOmxPicture.h).
  const PortGeometry& Geometry() const { return mGeometry; }

  // What the callbacks wrote down. Read these with the lock held.
  uint32_t FreeInputsLocked() const { return mNumInFree; }
  bool HasDoneOutputLocked() const { return mNumOutDone > 0; }
  bool PortChangedLocked() const { return mPortChanged; }
  uint32_t ErrorsLocked() const { return mErrors; }
  uint32_t LastErrorLocked() const { return mLastError; }
  // When the component reported the end of the stream as an event. 0: never.
  int64_t EosEventAtMsLocked() const { return mEosEventAtMs; }
  // Forgotten when a new drain begins, so that an old event does not end it.
  void ClearEosEventLocked() { mEosEventAtMs = 0; }
  // Since when the worker is inside a call of the component (a NowMs() time),
  // and which. 0: it is not. A call that does not return shows here, where
  // the reader's side can see it without the worker's help.
  int64_t BusySinceMsLocked() const { return mBusySinceMs; }
  const char* BusyWhatLocked() const { return mBusyWhat; }

private:
  static OMX_ERRORTYPE OnEvent(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                               OMX_EVENTTYPE aEvent, OMX_U32 aData1,
                               OMX_U32 aData2, OMX_PTR aEventData);
  static OMX_ERRORTYPE OnEmptyDone(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                                   OMX_BUFFERHEADERTYPE* aBuffer);
  static OMX_ERRORTYPE OnFillDone(OMX_HANDLETYPE aComponent, OMX_PTR aAppData,
                                  OMX_BUFFERHEADERTYPE* aBuffer);

  // Marks the worker as inside a call of the component for its lifetime.
  class Busy;
  friend class Busy;

  // The session a callback's aAppData names, with the table's lock held, or
  // null (the lock then not held). LeaveCallback releases the lock.
  static Session* EnterCallback(OMX_PTR aAppData);
  static void LeaveCallback();

  // Waits until *aCounter reaches aWant. False when the time is up first
  // (aMs from now, or aDeadlineMs as a NowMs() time), or, with aStopOnError,
  // when the component reports an error meanwhile.
  bool WaitCounter(const uint32_t* aCounter, uint32_t aWant, int aMs,
                   bool aStopOnError);
  bool WaitCounterUntil(const uint32_t* aCounter, uint32_t aWant,
                        int64_t aDeadlineMs, bool aStopOnError);
  // The calls of the component, each marked as "busy" while it lasts.
  OMX_ERRORTYPE Command(OMX_COMMANDTYPE aCommand, OMX_U32 aParam,
                        const char* aWhat);
  OMX_ERRORTYPE GetParam(OMX_INDEXTYPE aIndex, OMX_PTR aParam);
  OMX_ERRORTYPE SetParam(OMX_INDEXTYPE aIndex, OMX_PTR aParam);
  OMX_ERRORTYPE Allocate(OMX_BUFFERHEADERTYPE** aHeader, OMX_U32 aPort,
                         OMX_U32 aBytes);
  OMX_ERRORTYPE Free(OMX_U32 aPort, OMX_BUFFERHEADERTYPE* aHeader);
  OMX_ERRORTYPE Fill(OMX_BUFFERHEADERTYPE* aHeader);
  OMX_ERRORTYPE Empty(OMX_BUFFERHEADERTYPE* aHeader);

  OMX_ERRORTYPE SetConfig(OMX_INDEXTYPE aIndex, OMX_PTR aConfig);

  // The parts of an open that the decoder and the encoder share: the
  // component taken from the core, and, once its ports are set, the way to
  // Executing with every buffer made and the output buffers handed over.
  bool OpenComponent(const char* aName, int64_t aT0);
  bool Start(const OMX_PARAM_PORTDEFINITIONTYPE& aIn,
             const OMX_PARAM_PORTDEFINITIONTYPE& aOut, int64_t aT0,
             int aBudgetMs);

  void ReadGeometry(const OMX_PARAM_PORTDEFINITIONTYPE& aOut);
  void ResetState();

  pthread_mutex_t mLock;
  pthread_cond_t mCond;

  // The worker thread's.
  const Core* mCore = nullptr;
  OMX_HANDLETYPE mHandle = nullptr;
  // What the component has in place of this session's address. 0: not open.
  uintptr_t mCallbackId = 0;
  OMX_U32 mInPort = 0;
  OMX_U32 mOutPort = 1;
  // 0: Loaded. 1: Idle asked for. 2: Executing.
  int mPhase = 0;
  bool mBroken = false;
  // An encoder is open: the node kept ready for the next video
  // (JihadOmxCore's KeepReady) is the decoder's and is left as it is.
  bool mEncoder = false;
  uint32_t mKeepReadyMs = 0;
  uint32_t mReadyGeneration = 0;
  bool mTestOpenFail = false;
  uint32_t mTestOpenHangMs = 0;
  uint32_t mInBufferSize = 0;
  PortGeometry mGeometry;

  // Under mLock. mOut[i] is null once freed.
  OMX_BUFFERHEADERTYPE* mIn[kMaxBuffers];
  uint32_t mNumIn = 0;
  OMX_BUFFERHEADERTYPE* mOut[kMaxBuffers];
  // True while the buffer is not with the component.
  bool mOutWithUs[kMaxBuffers];
  uint32_t mNumOut = 0;
  OMX_BUFFERHEADERTYPE* mInFree[kMaxBuffers];
  uint32_t mNumInFree = 0;
  OMX_BUFFERHEADERTYPE* mOutDone[kMaxBuffers];
  uint32_t mNumOutDone = 0;
  // OMX_CommandStateSet completions, by state.
  uint32_t mStateDone[8];
  uint32_t mPortDisableDone = 0;
  uint32_t mPortEnableDone = 0;
  uint32_t mFlushDone = 0;
  bool mPortChanged = false;
  // The output port is being disabled for Reconfigure.
  bool mDisabling = false;
  uint32_t mErrors = 0;
  uint32_t mLastError = 0;
  int64_t mEosEventAtMs = 0;
  int64_t mBusySinceMs = 0;
  const char* mBusyWhat = "";
  // Buffers the component handed back that are not this session's.
  uint32_t mStrayBuffers = 0;
};

} // namespace jihadomx
} // namespace mozilla

#endif // JihadOmxSession_h_
