/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#if !defined(EMEDecoderModule_h_)
#define EMEDecoderModule_h_

#include "PlatformDecoderModule.h"
#include "PDMFactory.h"

namespace mozilla {

class CDMProxy;

// Makes decoders for encrypted tracks: the content decryption module decrypts
// each sample, and one of the engine's own decoders decodes it; or, for
// pictures of a module that hands out none of what it decrypts, the module
// decodes them too.
class EMEDecoderModule : public PlatformDecoderModule {
public:
  EMEDecoderModule(CDMProxy* aProxy, PDMFactory* aPDM);

  virtual ~EMEDecoderModule();

protected:
  // Decode thread.
  already_AddRefed<MediaDataDecoder>
  CreateVideoDecoder(const CreateDecoderParams& aParams) override;

  // Decode thread.
  already_AddRefed<MediaDataDecoder>
  CreateAudioDecoder(const CreateDecoderParams& aParams) override;

  ConversionRequired
  DecoderNeedsConversion(const TrackInfo& aConfig) const override;

  bool
  SupportsMimeType(const nsACString& aMimeType,
                   DecoderDoctorDiagnostics* aDiagnostics) const override;

private:
  already_AddRefed<MediaDataDecoder>
  CreateDecryptingDecoder(const CreateDecoderParams& aParams);

  RefPtr<CDMProxy> mProxy;
  // The engine's decoders for clear tracks.
  RefPtr<PDMFactory> mPDM;
};

} // namespace mozilla

#endif // EMEDecoderModule_h_
