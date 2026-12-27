/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "ClearKeyModule.h"

#include "ClearKeyCDM.h"

cdm::ContentDecryptionModule_10*
CreateClearKeyModule(cdm::Host_10* aHost)
{
  return new ClearKeyCDM(aHost);
}
