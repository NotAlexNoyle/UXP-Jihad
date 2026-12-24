/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if !defined(JihadOmxVideoDecoder_h_)
#define JihadOmxVideoDecoder_h_

// Jihad (T-695): H.264 decoded by the TouchPad's hardware decoder. The
// decoder object the reader holds is a thin shell. The work is done by a
// worker with a thread of its own (JihadOmxVideoDecoder.cpp), the only thread
// that calls the OpenMAX component. The shell asks the worker and waits a
// bounded time for its answer, so a component that stops answering costs a
// thread left behind and never a blocked reader.

#include "PlatformDecoderModule.h"
#include "mozilla/RefPtr.h"

namespace mozilla {

namespace jihadomx {
class Worker;
} // namespace jihadomx

class JihadOmxVideoDecoder final : public MediaDataDecoder
{
public:
  // The component opened and taken to Executing before this returns. Null
  // when it could not be, with nothing left open. The caller holds the
  // module's token. It is given back by the worker when the component is
  // closed, also when this returns null.
  static already_AddRefed<MediaDataDecoder>
  Create(const CreateDecoderParams& aParams);

  RefPtr<InitPromise> Init() override;
  void Input(MediaRawData* aSample) override;
  void Flush() override;
  void Drain() override;
  void Shutdown() override;
  void SetSeekThreshold(const media::TimeUnit& aTime) override;
  bool IsHardwareAccelerated(nsACString& aFailureReason) const override
  {
    return true;
  }
  const char* GetDescriptionName() const override
  {
    return "jihad omx h264 hardware decoder";
  }

private:
  explicit JihadOmxVideoDecoder(jihadomx::Worker* aWorker);
  ~JihadOmxVideoDecoder();

  RefPtr<jihadomx::Worker> mWorker;
  // The reader's thread only (Shutdown and the destructor).
  bool mShutdown = false;
};

} // namespace mozilla

#endif // JihadOmxVideoDecoder_h_
