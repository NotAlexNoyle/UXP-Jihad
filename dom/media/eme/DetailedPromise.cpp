/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "DetailedPromise.h"
#include "mozilla/dom/DOMException.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsPrintfCString.h"

namespace mozilla {
namespace dom {

DetailedPromise::DetailedPromise(nsIGlobalObject* aGlobal,
                                 const nsACString& aName)
  : Promise(aGlobal)
  , mName(aName)
  , mResponded(false)
  , mStartTime(TimeStamp::Now())
{
}

DetailedPromise::~DetailedPromise()
{
}

// The specification asks for a JavaScript TypeError here, not for a
// DOMException of that name.
bool
DetailedPromise::RejectWithTypeError(const nsACString& aReason)
{
  AutoJSAPI jsapi;
  if (!jsapi.Init(GetParentObject())) {
    return false;
  }
  JSContext* cx = jsapi.cx();
  NS_ConvertUTF8toUTF16 reason(aReason);
  JS::Rooted<JSString*> message(cx, JS_NewUCStringCopyN(cx, reason.get(), reason.Length()));
  JS::Rooted<JSString*> fileName(cx, JS_GetEmptyString(cx));
  JS::Rooted<JS::Value> error(cx);
  if (!message ||
      !JS::CreateError(cx, JSEXN_TYPEERR, nullptr, fileName, 0, 0, nullptr,
                       message, &error)) {
    JS_ClearPendingException(cx);
    return false;
  }
  Promise::MaybeReject(cx, error);
  return true;
}

void
DetailedPromise::MaybeReject(nsresult aArg, const nsACString& aReason)
{
  nsPrintfCString msg("%s promise rejected 0x%x '%s'", mName.get(), aArg,
                      PromiseFlatCString(aReason).get());
  EME_LOG(msg.get());

  LogToBrowserConsole(NS_ConvertUTF8toUTF16(msg));

  if (aArg == NS_ERROR_DOM_TYPE_ERR && RejectWithTypeError(aReason)) {
    return;
  }

  ErrorResult rv;
  rv.ThrowDOMException(aArg, aReason);
  Promise::MaybeReject(rv);
}

void
DetailedPromise::MaybeReject(ErrorResult&, const nsACString& aReason)
{
  NS_NOTREACHED("nsresult expected in MaybeReject()");
}

/* static */ already_AddRefed<DetailedPromise>
DetailedPromise::Create(nsIGlobalObject* aGlobal,
                        ErrorResult& aRv,
                        const nsACString& aName)
{
  RefPtr<DetailedPromise> promise = new DetailedPromise(aGlobal, aName);
  promise->CreateWrapper(nullptr, aRv);
  return aRv.Failed() ? nullptr : promise.forget();
}

} // namespace dom
} // namespace mozilla
