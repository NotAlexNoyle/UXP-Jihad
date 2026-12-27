/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef CDMValues_h_
#define CDMValues_h_

#include "clearkey/content_decryption_module.h"
#include "mozilla/dom/MediaKeyMessageEventBinding.h"
#include "mozilla/dom/MediaKeyStatusMapBinding.h"
#include "nsError.h"

// The interface's values as the engine's own.

namespace mozilla {

inline nsresult
ToNsresult(cdm::Exception aException)
{
  switch (aException) {
    case cdm::kExceptionTypeError: return NS_ERROR_DOM_TYPE_ERR;
    case cdm::kExceptionNotSupportedError: return NS_ERROR_DOM_NOT_SUPPORTED_ERR;
    case cdm::kExceptionInvalidStateError: return NS_ERROR_DOM_INVALID_STATE_ERR;
    case cdm::kExceptionQuotaExceededError: return NS_ERROR_DOM_QUOTA_EXCEEDED_ERR;
  }
  return NS_ERROR_DOM_INVALID_STATE_ERR;
}

inline dom::MediaKeyStatus
ToKeyStatus(cdm::KeyStatus aStatus)
{
  switch (aStatus) {
    case cdm::kUsable: return dom::MediaKeyStatus::Usable;
    case cdm::kInternalError: return dom::MediaKeyStatus::Internal_error;
    case cdm::kExpired: return dom::MediaKeyStatus::Expired;
    case cdm::kOutputRestricted: return dom::MediaKeyStatus::Output_restricted;
    case cdm::kOutputDownscaled: return dom::MediaKeyStatus::Output_downscaled;
    case cdm::kStatusPending: return dom::MediaKeyStatus::Status_pending;
    case cdm::kReleased: return dom::MediaKeyStatus::Released;
  }
  return dom::MediaKeyStatus::Internal_error;
}

inline dom::MediaKeyMessageType
ToMessageType(cdm::MessageType aType)
{
  switch (aType) {
    case cdm::kLicenseRequest: return dom::MediaKeyMessageType::License_request;
    case cdm::kLicenseRenewal: return dom::MediaKeyMessageType::License_renewal;
    case cdm::kLicenseRelease: return dom::MediaKeyMessageType::License_release;
    case cdm::kIndividualizationRequest: return dom::MediaKeyMessageType::Individualization_request;
  }
  return dom::MediaKeyMessageType::License_request;
}

inline cdm::HdcpVersion
ToHdcpVersion(uint32_t aTenths)
{
  switch (aTenths) {
    case 10: return cdm::kHdcpVersion1_0;
    case 11: return cdm::kHdcpVersion1_1;
    case 12: return cdm::kHdcpVersion1_2;
    case 13: return cdm::kHdcpVersion1_3;
    case 14: return cdm::kHdcpVersion1_4;
    case 20: return cdm::kHdcpVersion2_0;
    case 21: return cdm::kHdcpVersion2_1;
    case 22: return cdm::kHdcpVersion2_2;
    case 23: return cdm::kHdcpVersion2_3;
  }
  return cdm::kHdcpVersionNone;
}

} // namespace mozilla

#endif // CDMValues_h_
