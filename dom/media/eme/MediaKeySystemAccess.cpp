/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/dom/MediaKeySystemAccess.h"

#include "DecoderTraits.h"
#include "VideoUtils.h"
#include "mozilla/EMEUtils.h"
#include "mozilla/Preferences.h"
#include "mozilla/Services.h"
#include "mozilla/dom/MediaKeySession.h"
#include "mozilla/dom/MediaKeys.h"
#include "mozilla/dom/MediaSource.h"
#include "nsIObserverService.h"
#include "nsNetUtil.h"
#include "nsUnicharUtils.h"

namespace mozilla {
namespace dom {

NS_IMPL_CYCLE_COLLECTION_WRAPPERCACHE(MediaKeySystemAccess,
                                      mParent)
NS_IMPL_CYCLE_COLLECTING_ADDREF(MediaKeySystemAccess)
NS_IMPL_CYCLE_COLLECTING_RELEASE(MediaKeySystemAccess)
NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(MediaKeySystemAccess)
  NS_WRAPPERCACHE_INTERFACE_MAP_ENTRY
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

MediaKeySystemAccess::MediaKeySystemAccess(nsPIDOMWindowInner* aParent,
                                           const nsAString& aKeySystem,
                                           const MediaKeySystemConfiguration& aConfig)
  : mParent(aParent)
  , mKeySystem(aKeySystem)
  , mConfig(aConfig)
{
}

MediaKeySystemAccess::~MediaKeySystemAccess()
{
}

JSObject*
MediaKeySystemAccess::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return MediaKeySystemAccessBinding::Wrap(aCx, this, aGivenProto);
}

nsPIDOMWindowInner*
MediaKeySystemAccess::GetParentObject() const
{
  return mParent;
}

void
MediaKeySystemAccess::GetKeySystem(nsString& aOutKeySystem) const
{
  aOutKeySystem.Assign(mKeySystem);
}

void
MediaKeySystemAccess::GetConfiguration(MediaKeySystemConfiguration& aConfig)
{
  aConfig = mConfig;
}

already_AddRefed<Promise>
MediaKeySystemAccess::CreateMediaKeys(ErrorResult& aRv)
{
  RefPtr<MediaKeys> keys(new MediaKeys(mParent,
                                       mKeySystem,
                                       mConfig));
  return keys->Init(aRv);
}

/* static */
bool
MediaKeySystemAccess::IsAnyKeySystemOn()
{
  return Preferences::GetBool("media.eme.clearkey.testing", false) ||
         Preferences::GetBool("media.eme.widevine.enabled", false);
}

/* static */
MediaKeySystemStatus
MediaKeySystemAccess::GetKeySystemStatus(const nsAString& aKeySystem,
                                         nsACString& aOutMessage)
{
  // Clear Key is for the conformance tests: it protects nothing.
  if (IsClearkeyKeySystem(aKeySystem) &&
      Preferences::GetBool("media.eme.clearkey.testing", false)) {
    return MediaKeySystemStatus::Available;
  }

  if (IsWidevineKeySystem(aKeySystem)) {
    if (!Preferences::GetBool("media.eme.widevine.enabled", false)) {
      aOutMessage = NS_LITERAL_CSTRING("Widevine EME disabled");
      return MediaKeySystemStatus::Cdm_disabled;
    }
    nsAdoptingCString module = Preferences::GetCString("media.eme.widevine.module");
    if (!module.IsEmpty() && !access(module.get(), R_OK)) {
      return MediaKeySystemStatus::Available;
    }
    aOutMessage = NS_LITERAL_CSTRING("CDM is not installed");
    return MediaKeySystemStatus::Cdm_not_installed;
  }

  aOutMessage = NS_LITERAL_CSTRING("Key system is unsupported");
  return MediaKeySystemStatus::Cdm_not_supported;
}

enum CodecType
{
  Audio,
  Video,
  Invalid
};

struct EMECodec
{
  const char* mName;
  CodecType mType;
};

static const EMECodec kCodecAAC = { "aac", Audio };
static const EMECodec kCodecOpus = { "opus", Audio };
static const EMECodec kCodecVorbis = { "vorbis", Audio };
static const EMECodec kCodecH264 = { "h264", Video };
static const EMECodec kCodecVP8 = { "vp8", Video };
static const EMECodec kCodecVP9 = { "vp9", Video };

// Null for a codec string that is not known. Codec strings are case-sensitive.
static const EMECodec*
ToEMECodec(const nsString& aCodec)
{
  if (IsAACCodecString(aCodec)) {
    return &kCodecAAC;
  }
  if (aCodec.EqualsLiteral("opus")) {
    return &kCodecOpus;
  }
  if (aCodec.EqualsLiteral("vorbis")) {
    return &kCodecVorbis;
  }
  if (IsH264CodecString(aCodec)) {
    return &kCodecH264;
  }
  if (IsVP8CodecString(aCodec)) {
    return &kCodecVP8;
  }
  if (IsVP9CodecString(aCodec)) {
    return &kCodecVP9;
  }
  return nullptr;
}

enum class KeySystemFeatureSupport
{
  Prohibited = 1,
  Requestable = 2,
  Required = 3,
};

// What ClearKey decrypts the engine's own decoders decode, and so they do
// Widevine's sound; its pictures its module decodes (EMEDecoderModule).
struct KeySystemConfig
{
  nsTArray<nsString> mInitDataTypes;
  KeySystemFeatureSupport mPersistentState = KeySystemFeatureSupport::Prohibited;
  KeySystemFeatureSupport mDistinctiveIdentifier = KeySystemFeatureSupport::Prohibited;
  nsTArray<MediaKeySessionType> mSessionTypes;
  nsTArray<nsString> mAudioRobustness;
  nsTArray<nsString> mVideoRobustness;
  nsTArray<const EMECodec*> mMP4;
  nsTArray<const EMECodec*> mWebM;
};

static bool
GetKeySystemConfig(const nsAString& aKeySystem, KeySystemConfig& aOutKeySystemConfig)
{
  nsAutoCString message;
  if (MediaKeySystemAccess::GetKeySystemStatus(aKeySystem, message) !=
      MediaKeySystemStatus::Available) {
    return false;
  }

  KeySystemConfig& config = aOutKeySystemConfig;
  config.mInitDataTypes.AppendElement(NS_LITERAL_STRING("cenc"));
  config.mInitDataTypes.AppendElement(NS_LITERAL_STRING("keyids"));
  config.mInitDataTypes.AppendElement(NS_LITERAL_STRING("webm"));
  config.mSessionTypes.AppendElement(MediaKeySessionType::Temporary);
  if (IsWidevineKeySystem(aKeySystem)) {
    // The module works in software. Sound it hands back decrypted; a picture
    // leaves it only decoded.
    config.mAudioRobustness.AppendElement(NS_LITERAL_STRING("SW_SECURE_CRYPTO"));
    config.mVideoRobustness.AppendElement(NS_LITERAL_STRING("SW_SECURE_CRYPTO"));
    config.mVideoRobustness.AppendElement(NS_LITERAL_STRING("SW_SECURE_DECODE"));
  }
  config.mMP4.AppendElement(&kCodecAAC);
  config.mMP4.AppendElement(&kCodecH264);
  config.mWebM.AppendElement(&kCodecVorbis);
  config.mWebM.AppendElement(&kCodecOpus);
  config.mWebM.AppendElement(&kCodecVP8);
  config.mWebM.AppendElement(&kCodecVP9);
  return true;
}

/* static */
bool
MediaKeySystemAccess::KeySystemSupportsInitDataType(const nsAString& aKeySystem,
                                                    const nsAString& aInitDataType)
{
  KeySystemConfig implementation;
  return GetKeySystemConfig(aKeySystem, implementation) &&
         implementation.mInitDataTypes.Contains(aInitDataType);
}

static bool
ToSessionType(const nsAString& aSessionType, MediaKeySessionType& aOutType)
{
  using MediaKeySessionTypeValues::strings;
  const char* temporary =
    strings[static_cast<uint32_t>(MediaKeySessionType::Temporary)].value;
  if (aSessionType.EqualsASCII(temporary)) {
    aOutType = MediaKeySessionType::Temporary;
    return true;
  }
  const char* persistentLicense =
    strings[static_cast<uint32_t>(MediaKeySessionType::Persistent_license)].value;
  if (aSessionType.EqualsASCII(persistentLicense)) {
    aOutType = MediaKeySessionType::Persistent_license;
    return true;
  }
  return false;
}

// 5.2.1 Is persistent session type?
static bool
IsPersistentSessionType(MediaKeySessionType aSessionType)
{
  return aSessionType == MediaKeySessionType::Persistent_license;
}

// The parts of a media type this algorithm asks about.
struct MediaMIMEType
{
  // Type and subtype, in lower case.
  nsString mContainer;
  // The codecs parameter's list. Empty if there is no such parameter.
  nsTArray<nsString> mCodecs;
};

static bool
IsHTTPWhitespace(char16_t aChar)
{
  return aChar == ' ' || aChar == '\t' || aChar == '\n' || aChar == '\r';
}

static bool
IsHTTPToken(const nsAString& aString)
{
  return !aString.IsEmpty() && IsASCII(aString) &&
         NS_IsValidHTTPToken(NS_ConvertUTF16toUTF8(aString));
}

static bool
IsHTTPQuotedStringTokens(const nsAString& aString)
{
  for (uint32_t i = 0; i < aString.Length(); i++) {
    const char16_t c = aString[i];
    if (c != '\t' && (c < 0x20 || c == 0x7f || c > 0xff)) {
      return false;
    }
  }
  return true;
}

static nsString
TrimHTTPWhitespace(const nsAString& aString)
{
  uint32_t start = 0;
  uint32_t end = aString.Length();
  while (start < end && IsHTTPWhitespace(aString[start])) {
    start++;
  }
  while (end > start && IsHTTPWhitespace(aString[end - 1])) {
    end--;
  }
  return nsString(Substring(aString, start, end - start));
}

// "Parse a MIME type" of the MIME Sniffing standard. nsContentTypeParser takes
// a parameter's name wherever it stands in the string, in another parameter's
// value too. Returns false for an invalid type, for a list of codecs with an
// empty entry, and for a parameter other than codecs and profiles.
static bool
ParseMediaMIMEType(const nsAString& aType, MediaMIMEType& aOut)
{
  const nsString input = TrimHTTPWhitespace(aType);
  const uint32_t length = input.Length();
  const int32_t slash = input.FindChar('/');
  if (slash < 0) {
    return false;
  }
  int32_t semicolon = input.FindChar(';', slash);
  uint32_t pos = semicolon < 0 ? length : uint32_t(semicolon);
  const nsString type(Substring(input, 0, slash));
  const nsString subtype = TrimHTTPWhitespace(Substring(input, slash + 1, pos - slash - 1));
  if (!IsHTTPToken(type) || !IsHTTPToken(subtype)) {
    return false;
  }
  aOut.mContainer = type + NS_LITERAL_STRING("/") + subtype;
  ToLowerCase(aOut.mContainer);

  bool sawCodecs = false;
  nsString codecs;
  while (pos < length) {
    // At a semicolon.
    pos++;
    while (pos < length && IsHTTPWhitespace(input[pos])) {
      pos++;
    }
    const uint32_t nameStart = pos;
    while (pos < length && input[pos] != ';' && input[pos] != '=') {
      pos++;
    }
    nsString name(Substring(input, nameStart, pos - nameStart));
    ToLowerCase(name);
    if (pos == length) {
      break;
    }
    if (input[pos] == ';') {
      // A name without a value is no parameter.
      continue;
    }
    pos++;

    nsString value;
    if (pos < length && input[pos] == '"') {
      pos++;
      while (pos < length && input[pos] != '"') {
        if (input[pos] == '\\' && pos + 1 < length) {
          pos++;
        }
        value.Append(input[pos]);
        pos++;
      }
      while (pos < length && input[pos] != ';') {
        pos++;
      }
    } else {
      const uint32_t valueStart = pos;
      while (pos < length && input[pos] != ';') {
        pos++;
      }
      value = TrimHTTPWhitespace(Substring(input, valueStart, pos - valueStart));
      if (value.IsEmpty()) {
        continue;
      }
    }

    if (!IsHTTPToken(name) || !IsHTTPQuotedStringTokens(value)) {
      // Not a valid parameter, and not one of the type's then.
      continue;
    }
    if (name.EqualsLiteral("codecs")) {
      // The first of a name counts.
      if (!sawCodecs) {
        sawCodecs = true;
        codecs = value;
      }
    } else if (!name.EqualsLiteral("profiles")) {
      return false;
    }
  }

  if (sawCodecs) {
    uint32_t start = 0;
    for (;;) {
      const int32_t comma = codecs.FindChar(',', start);
      const uint32_t end = comma < 0 ? codecs.Length() : uint32_t(comma);
      const nsString codec = TrimHTTPWhitespace(Substring(codecs, start, end - start));
      if (codec.IsEmpty()) {
        return false;
      }
      aOut.mCodecs.AppendElement(codec);
      if (comma < 0) {
        break;
      }
      start = end + 1;
    }
  }
  return true;
}

// Whether an encrypted track of this capability can be played.
// aReason is set if not.
static bool
IsCapabilitySupported(const CodecType aCodecType,
                      const MediaKeySystemMediaCapability& aCapability,
                      const KeySystemConfig& aKeySystem,
                      DecoderDoctorDiagnostics* aDiagnostics,
                      const char*& aReason)
{
  MediaMIMEType type;
  if (!ParseMediaMIMEType(aCapability.mContentType, type)) {
    aReason = "contentType is invalid or has a parameter that is not known";
    return false;
  }

  // If the user agent does not support container, continue to the next iteration.
  NS_ConvertUTF16toUTF8 container(type.mContainer);
  const bool isMP4 = DecoderTraits::IsMP4TypeAndEnabled(container, aDiagnostics);
  const bool isWebM = DecoderTraits::IsWebMTypeAndEnabled(container);
  if (!isMP4 && !isWebM) {
    aReason = "container is not supported";
    return false;
  }

  // If content type is not strictly a audio/video type, continue to the next iteration.
  if (!StringBeginsWith(type.mContainer, aCodecType == Audio ? NS_LITERAL_STRING("audio/")
                                                             : NS_LITERAL_STRING("video/"))) {
    aReason = "an audio type among the video capabilities, or the other way about";
    return false;
  }

  // Without a list of codecs, those the container implies are meant.
  nsTArray<const EMECodec*> codecs;
  for (const nsString& codecString : type.mCodecs) {
    const EMECodec* codec = ToEMECodec(codecString);
    if (!codec) {
      aReason = "a codec is not known";
      return false;
    }
    codecs.AppendElement(codec);
  }
  if (codecs.IsEmpty()) {
    if (isMP4) {
      codecs.AppendElement(aCodecType == Audio ? &kCodecAAC : &kCodecH264);
    } else {
      codecs.AppendElement(aCodecType == Audio ? &kCodecVorbis : &kCodecVP8);
    }
  }
  const nsTArray<const EMECodec*>& decrypts = isMP4 ? aKeySystem.mMP4 : aKeySystem.mWebM;
  for (const EMECodec* codec : codecs) {
    if (codec->mType != aCodecType || !decrypts.Contains(codec)) {
      aReason = "a codec does not go with the container or the kind of track";
      return false;
    }
  }

  // If robustness is not the empty string and contains an unrecognized
  // value or a value not supported by implementation, continue to the
  // next iteration. String comparison is case-sensitive.
  const nsTArray<nsString>& robustness = aCodecType == Audio ? aKeySystem.mAudioRobustness : aKeySystem.mVideoRobustness;
  if (!aCapability.mRobustness.IsEmpty() &&
      !robustness.Contains(aCapability.mRobustness)) {
    aReason = "robustness is not supported";
    return false;
  }

  // Null leaves the scheme open. Streams of the scheme "cbcs" are not decrypted.
  if (!aCapability.mEncryptionScheme.IsVoid() &&
      !aCapability.mEncryptionScheme.EqualsLiteral("cenc")) {
    aReason = "encryptionScheme is not supported";
    return false;
  }

  // The engine is asked in the form its own parser reads without fault.
  nsString plainType(type.mContainer);
  if (!type.mCodecs.IsEmpty()) {
    plainType.AppendLiteral("; codecs=\"");
    for (size_t i = 0; i < type.mCodecs.Length(); i++) {
      if (i) {
        plainType.AppendLiteral(", ");
      }
      plainType.Append(type.mCodecs[i]);
    }
    plainType.Append('"');
  }
  if (NS_FAILED(MediaSource::IsTypeSupported(plainType, aDiagnostics))) {
    aReason = "the engine does not play the type";
    return false;
  }
  return true;
}

// 3.1.2.3 Get Supported Capabilities for Audio/Video Type
static Sequence<MediaKeySystemMediaCapability>
GetSupportedCapabilities(const CodecType aCodecType,
                         const nsTArray<MediaKeySystemMediaCapability>& aRequestedCapabilities,
                         const KeySystemConfig& aKeySystem,
                         DecoderDoctorDiagnostics* aDiagnostics)
{
  // Let supported media capabilities be an empty sequence of
  // MediaKeySystemMediaCapability dictionaries.
  Sequence<MediaKeySystemMediaCapability> supportedCapabilities;

  // For each requested media capability in requested media capabilities:
  for (const MediaKeySystemMediaCapability& capability : aRequestedCapabilities) {
    // If content type is the empty string, return null.
    if (capability.mContentType.IsEmpty()) {
      EME_LOG("MediaKeySystemMediaCapability rejected: contentType is empty");
      return Sequence<MediaKeySystemMediaCapability>();
    }
    const char* reason = nullptr;
    if (!IsCapabilitySupported(aCodecType, capability, aKeySystem, aDiagnostics, reason)) {
      EME_LOG("MediaKeySystemMediaCapability('%s','%s') unsupported: %s",
              NS_ConvertUTF16toUTF8(capability.mContentType).get(),
              NS_ConvertUTF16toUTF8(capability.mRobustness).get(),
              reason);
      continue;
    }
    // ... add requested media capability to supported media capabilities.
    if (!supportedCapabilities.AppendElement(capability, mozilla::fallible)) {
      NS_WARNING("GetSupportedCapabilities: Malloc failure");
      return Sequence<MediaKeySystemMediaCapability>();
    }

    // Note: omitting steps 3.13.2, our robustness is not sophisticated enough
    // to require considering all requirements together.
  }
  return Move(supportedCapabilities);
}

// "Get Supported Configuration and Consent" algorithm, steps 4-7 for
// distinctive identifier, and steps 8-11 for persistent state. The steps
// are the same for both requirements/features, so we factor them out into
// a single function.
static bool
CheckRequirement(const MediaKeysRequirement aRequirement,
                 const KeySystemFeatureSupport aFeatureSupport,
                 MediaKeysRequirement& aOutRequirement)
{
  // Let requirement be the value of candidate configuration's member.
  MediaKeysRequirement requirement = aRequirement;
  // If requirement is "optional" and feature is not allowed according to
  // restrictions, set requirement to "not-allowed".
  if (aRequirement == MediaKeysRequirement::Optional &&
      aFeatureSupport == KeySystemFeatureSupport::Prohibited) {
    requirement = MediaKeysRequirement::Not_allowed;
  }

  // Follow the steps for requirement from the following list:
  switch (requirement) {
    case MediaKeysRequirement::Required: {
      // If the implementation does not support use of requirement in combination
      // with accumulated configuration and restrictions, return NotSupported.
      if (aFeatureSupport == KeySystemFeatureSupport::Prohibited) {
        return false;
      }
      break;
    }
    case MediaKeysRequirement::Optional: {
      // Continue with the following steps.
      break;
    }
    case MediaKeysRequirement::Not_allowed: {
      // If the implementation requires use of feature in combination with
      // accumulated configuration and restrictions, return NotSupported.
      if (aFeatureSupport == KeySystemFeatureSupport::Required) {
        return false;
      }
      break;
    }
    default: {
      return false;
    }
  }

  // Set the requirement member of accumulated configuration to equal
  // calculated requirement.
  aOutRequirement = requirement;

  return true;
}

// 3.1.2.2, step 12
// Follow the steps for the first matching condition from the following list:
// If the sessionTypes member is present in candidate configuration.
// Let session types be candidate configuration's sessionTypes member.
// Otherwise let session types be ["temporary"].
// Note: This returns an empty array on malloc failure.
static Sequence<nsString>
UnboxSessionTypes(const Optional<Sequence<nsString>>& aSessionTypes)
{
  Sequence<nsString> sessionTypes;
  if (aSessionTypes.WasPassed()) {
    sessionTypes = aSessionTypes.Value();
  } else {
    using MediaKeySessionTypeValues::strings;
    const char* temporary = strings[static_cast<uint32_t>(MediaKeySessionType::Temporary)].value;
    // Note: fallible. Results in an empty array.
    sessionTypes.AppendElement(NS_ConvertUTF8toUTF16(nsDependentCString(temporary)), mozilla::fallible);
  }
  return sessionTypes;
}

// 3.1.2.2 Get Supported Configuration and Consent
static bool
GetSupportedConfig(const KeySystemConfig& aKeySystem,
                   const MediaKeySystemConfiguration& aCandidate,
                   MediaKeySystemConfiguration& aOutConfig,
                   DecoderDoctorDiagnostics* aDiagnostics)
{
  // Let accumulated configuration be a new MediaKeySystemConfiguration dictionary.
  MediaKeySystemConfiguration config;
  // Set the label member of accumulated configuration to equal the label member of
  // candidate configuration.
  config.mLabel = aCandidate.mLabel;
  // If the initDataTypes member of candidate configuration is non-empty, run the
  // following steps:
  if (!aCandidate.mInitDataTypes.IsEmpty()) {
    // Let supported types be an empty sequence of DOMStrings.
    nsTArray<nsString> supportedTypes;
    // For each value in candidate configuration's initDataTypes member:
    for (const nsString& initDataType : aCandidate.mInitDataTypes) {
      // Let initDataType be the value.
      // If the implementation supports generating requests based on initDataType,
      // add initDataType to supported types. String comparison is case-sensitive.
      // The empty string is never supported.
      if (aKeySystem.mInitDataTypes.Contains(initDataType)) {
        supportedTypes.AppendElement(initDataType);
      }
    }
    // If supported types is empty, return NotSupported.
    if (supportedTypes.IsEmpty()) {
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "no supported initDataTypes provided.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
      return false;
    }
    // Set the initDataTypes member of accumulated configuration to supported types.
    if (!config.mInitDataTypes.Assign(supportedTypes)) {
      return false;
    }
  }

  if (!CheckRequirement(aCandidate.mDistinctiveIdentifier,
                        aKeySystem.mDistinctiveIdentifier,
                        config.mDistinctiveIdentifier)) {
    EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
            "distinctiveIdentifier requirement not satisfied.",
            NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
    return false;
  }

  if (!CheckRequirement(aCandidate.mPersistentState,
                        aKeySystem.mPersistentState,
                        config.mPersistentState)) {
    EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
            "persistentState requirement not satisfied.",
            NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
    return false;
  }

  Sequence<nsString> sessionTypes(UnboxSessionTypes(aCandidate.mSessionTypes));
  if (sessionTypes.IsEmpty()) {
    // Malloc failure.
    return false;
  }

  // For each value in session types:
  for (const auto& sessionTypeString : sessionTypes) {
    // Let session type be the value.
    MediaKeySessionType sessionType;
    if (!ToSessionType(sessionTypeString, sessionType)) {
      // (Assume invalid sessionType is unsupported as per steps below).
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "invalid session type specified.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
      return false;
    }
    // If accumulated configuration's persistentState value is "not-allowed"
    // and the Is persistent session type? algorithm returns true for session
    // type return NotSupported.
    if (config.mPersistentState == MediaKeysRequirement::Not_allowed &&
        IsPersistentSessionType(sessionType)) {
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "persistent session requested but keysystem doesn't"
              "support persistent state.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
      return false;
    }
    // If the implementation does not support session type in combination
    // with accumulated configuration and restrictions for other reasons,
    // return NotSupported.
    if (!aKeySystem.mSessionTypes.Contains(sessionType)) {
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "session type '%s' unsupported by keySystem.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get(),
              NS_ConvertUTF16toUTF8(sessionTypeString).get());
      return false;
    }
    // If accumulated configuration's persistentState value is "optional"
    // and the result of running the Is persistent session type? algorithm
    // on session type is true, change accumulated configuration's
    // persistentState value to "required".
    if (config.mPersistentState == MediaKeysRequirement::Optional &&
        IsPersistentSessionType(sessionType)) {
      config.mPersistentState = MediaKeysRequirement::Required;
    }
  }
  // Set the sessionTypes member of accumulated configuration to session types.
  config.mSessionTypes.Construct(Move(sessionTypes));

  // If the videoCapabilities and audioCapabilities members in candidate
  // configuration are both empty, return NotSupported.
  if (aCandidate.mVideoCapabilities.IsEmpty() &&
      aCandidate.mAudioCapabilities.IsEmpty()) {
    EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
            "no audio and no video capabilities.",
            NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
    return false;
  }

  // If the videoCapabilities member in candidate configuration is non-empty:
  if (!aCandidate.mVideoCapabilities.IsEmpty()) {
    // Let video capabilities be the result of executing the Get Supported
    // Capabilities for Audio/Video Type algorithm on Video, candidate
    // configuration's videoCapabilities member, accumulated configuration,
    // and restrictions.
    Sequence<MediaKeySystemMediaCapability> caps =
      GetSupportedCapabilities(Video,
                               aCandidate.mVideoCapabilities,
                               aKeySystem,
                               aDiagnostics);
    // If video capabilities is null, return NotSupported.
    if (caps.IsEmpty()) {
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "no supported video capabilities.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
      return false;
    }
    // Set the videoCapabilities member of accumulated configuration to video capabilities.
    config.mVideoCapabilities = Move(caps);
  } else {
    // Otherwise:
    // Set the videoCapabilities member of accumulated configuration to an empty sequence.
  }

  // If the audioCapabilities member in candidate configuration is non-empty:
  if (!aCandidate.mAudioCapabilities.IsEmpty()) {
    // Let audio capabilities be the result of executing the Get Supported Capabilities
    // for Audio/Video Type algorithm on Audio, candidate configuration's audioCapabilities
    // member, accumulated configuration, and restrictions.
    Sequence<MediaKeySystemMediaCapability> caps =
      GetSupportedCapabilities(Audio,
                               aCandidate.mAudioCapabilities,
                               aKeySystem,
                               aDiagnostics);
    // If audio capabilities is null, return NotSupported.
    if (caps.IsEmpty()) {
      EME_LOG("MediaKeySystemConfiguration (label='%s') rejected; "
              "no supported audio capabilities.",
              NS_ConvertUTF16toUTF8(aCandidate.mLabel).get());
      return false;
    }
    // Set the audioCapabilities member of accumulated configuration to audio capabilities.
    config.mAudioCapabilities = Move(caps);
  } else {
    // Otherwise:
    // Set the audioCapabilities member of accumulated configuration to an empty sequence.
  }

  // If accumulated configuration's distinctiveIdentifier value is "optional", follow the
  // steps for the first matching condition from the following list:
  if (config.mDistinctiveIdentifier == MediaKeysRequirement::Optional) {
    // If the implementation requires use Distinctive Identifier(s) or
    // Distinctive Permanent Identifier(s) for any of the combinations
    // in accumulated configuration
    if (aKeySystem.mDistinctiveIdentifier == KeySystemFeatureSupport::Required) {
      // Change accumulated configuration's distinctiveIdentifier value to "required".
      config.mDistinctiveIdentifier = MediaKeysRequirement::Required;
    } else {
      // Otherwise, change accumulated configuration's distinctiveIdentifier
      // value to "not-allowed".
      config.mDistinctiveIdentifier = MediaKeysRequirement::Not_allowed;
    }
  }

  // If accumulated configuration's persistentState value is "optional", follow the
  // steps for the first matching condition from the following list:
  if (config.mPersistentState == MediaKeysRequirement::Optional) {
    // If the implementation requires persisting state for any of the combinations
    // in accumulated configuration
    if (aKeySystem.mPersistentState == KeySystemFeatureSupport::Required) {
      // Change accumulated configuration's persistentState value to "required".
      config.mPersistentState = MediaKeysRequirement::Required;
    } else {
      // Otherwise, change accumulated configuration's persistentState
      // value to "not-allowed".
      config.mPersistentState = MediaKeysRequirement::Not_allowed;
    }
  }

  // Note: Omitting steps 20-22. We don't ask for consent.

  // Return accumulated configuration.
  aOutConfig = config;

  return true;
}

/* static */
bool
MediaKeySystemAccess::GetSupportedConfig(const nsAString& aKeySystem,
                                         const Sequence<MediaKeySystemConfiguration>& aConfigs,
                                         MediaKeySystemConfiguration& aOutConfig,
                                         DecoderDoctorDiagnostics* aDiagnostics)
{
  KeySystemConfig implementation;
  if (!GetKeySystemConfig(aKeySystem, implementation)) {
    return false;
  }
  for (const MediaKeySystemConfiguration& candidate : aConfigs) {
    if (mozilla::dom::GetSupportedConfig(implementation,
                                         candidate,
                                         aOutConfig,
                                         aDiagnostics)) {
      return true;
    }
  }

  return false;
}


/* static */
void
MediaKeySystemAccess::NotifyObservers(nsPIDOMWindowInner* aWindow,
                                      const nsAString& aKeySystem,
                                      MediaKeySystemStatus aStatus)
{
  RequestMediaKeySystemAccessNotification data;
  data.mKeySystem = aKeySystem;
  data.mStatus = aStatus;
  nsAutoString json;
  data.ToJSON(json);
  EME_LOG("MediaKeySystemAccess::NotifyObservers() %s", NS_ConvertUTF16toUTF8(json).get());
  nsCOMPtr<nsIObserverService> obs = services::GetObserverService();
  if (obs) {
    obs->NotifyObservers(aWindow, "mediakeys-request", json.get());
  }
}

} // namespace dom
} // namespace mozilla
