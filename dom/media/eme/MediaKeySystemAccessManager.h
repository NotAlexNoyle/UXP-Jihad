/* This Source Code Form is subject to the terms of the Mozilla Public
* License, v. 2.0. If a copy of the MPL was not distributed with this
* file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_MediaKeySystemAccessManager_h
#define mozilla_dom_MediaKeySystemAccessManager_h

#include "mozilla/dom/MediaKeySystemAccess.h"
#include "nsCycleCollectionParticipant.h"
#include "nsISupportsImpl.h"

namespace mozilla {
namespace dom {

class DetailedPromise;

// Answers one window's navigator.requestMediaKeySystemAccess().
class MediaKeySystemAccessManager final : public nsISupports
{
public:
  explicit MediaKeySystemAccessManager(nsPIDOMWindowInner* aWindow);

  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_CLASS(MediaKeySystemAccessManager)

  void Request(DetailedPromise* aPromise,
               const nsAString& aKeySystem,
               const Sequence<MediaKeySystemConfiguration>& aConfig);

private:
  ~MediaKeySystemAccessManager();

  nsCOMPtr<nsPIDOMWindowInner> mWindow;
  // The user was told that this window's page wants a module they can turn on.
  // Pages ask many times over, once for each configuration they know.
  bool mNotified;
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_MediaKeySystemAccessManager_h
