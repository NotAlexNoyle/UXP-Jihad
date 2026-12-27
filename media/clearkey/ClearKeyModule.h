/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef ClearKeyModule_h
#define ClearKeyModule_h

#include <stddef.h>

#include "content_decryption_module.h"

// The caller ends the module with Destroy(). All of the module's instances
// share one table of keys, so all of them are used on one thread at a time.
cdm::ContentDecryptionModule_10* CreateClearKeyModule(cdm::Host_10* aHost);

#endif
