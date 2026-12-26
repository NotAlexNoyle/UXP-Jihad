/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* vim: set ts=2 et sw=2 tw=80: */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_ScriptTextBuffer_h
#define mozilla_dom_ScriptTextBuffer_h

#include <algorithm>
#include "js/Utility.h"
#include "mozilla/PodOperations.h"
#include "nsCOMPtr.h"
#include "nsIHttpChannel.h"
#include "nsIIncrementalStreamLoader.h"
#include "nsString.h"
#include "nsTArray.h"

namespace mozilla {
namespace dom {

/*
 * Jihad: the text of a script while it arrives. Our allocator (mozjemalloc)
 * moves what is larger than a megabyte whenever it grows or shrinks, and both
 * copies are resident meanwhile; so the text is never moved: it is written once
 * into room for all of it where its length is known, and else in pieces which
 * are joined once, each let go as soon as it is copied.
 */
class ScriptTextBuffer final
{
public:
  ScriptTextBuffer() : mLength(0) {}
  ~ScriptTextBuffer() { Clear(); }

  // The length of what aLoader loads, as far as it tells that of the text (a
  // character a byte at most), or 0.
  static size_t ExpectedLength(nsIIncrementalStreamLoader* aLoader)
  {
    nsCOMPtr<nsIRequest> request;
    aLoader->GetRequest(getter_AddRefs(request));
    nsCOMPtr<nsIChannel> channel = do_QueryInterface(request);
    int64_t length = -1;
    if (!channel || NS_FAILED(channel->GetContentLength(&length)) ||
        length <= 0 || length >= 64 * 1024 * 1024) {
      return 0;
    }
    // That of a compressed one is the length as it is sent.
    nsCOMPtr<nsIHttpChannel> http = do_QueryInterface(channel);
    nsAutoCString encoding;
    if (http &&
        NS_SUCCEEDED(http->GetResponseHeader(NS_LITERAL_CSTRING("Content-Encoding"),
                                             encoding)) &&
        !encoding.IsEmpty()) {
      return 0;
    }
    return size_t(length);
  }

  bool IsEmpty() const { return mPieces.IsEmpty(); }

  // Room for aRoom characters behind what there is, or null. aExpected, for the
  // first, is the ExpectedLength.
  char16_t* Reserve(size_t aRoom, size_t aExpected = 0)
  {
    if (!mPieces.IsEmpty()) {
      Piece& last = mPieces.LastElement();
      if (last.mCapacity - last.mLength >= aRoom) {
        return last.mText + last.mLength;
      }
    }
    size_t capacity = aExpected
      ? aExpected + 16
      : std::min(std::max(mLength, size_t(8 * 1024)), kLargePiece);
    capacity = std::max(capacity, aRoom);
    char16_t* text = js_pod_malloc<char16_t>(capacity);
    if (!text && capacity > aRoom) {
      // A length that is not so is no reason to fail.
      capacity = aRoom;
      text = js_pod_malloc<char16_t>(capacity);
    }
    if (text) {
      Piece* piece = mPieces.AppendElement();
      piece->mText = text;
      piece->mLength = 0;
      piece->mCapacity = capacity;
    }
    return text;
  }

  // That many characters were written to what Reserve gave.
  void Wrote(size_t aLength)
  {
    Piece& last = mPieces.LastElement();
    MOZ_ASSERT(aLength <= last.mCapacity - last.mLength);
    last.mLength += aLength;
    mLength += aLength;
  }

  // The whole text, for js_free, and nothing left here. Null where there is
  // none, and with NS_ERROR_OUT_OF_MEMORY where there is no room for it.
  nsresult Take(char16_t** aText, size_t* aLength)
  {
    *aText = nullptr;
    *aLength = 0;
    if (!mLength) {
      Clear();
      return NS_OK;
    }

    char16_t* text;
    if (mPieces.Length() == 1) {
      Piece& only = mPieces[0];
      text = only.mText;
      // What was never written of a large one takes no memory, only addresses.
      if (only.mLength < kLargePiece && only.mCapacity - only.mLength > 2048) {
        if (void* less = js_realloc(text, only.mLength * sizeof(char16_t))) {
          text = static_cast<char16_t*>(less);
        }
      }
    } else {
      text = js_pod_malloc<char16_t>(mLength);
      if (!text) {
        Clear();
        return NS_ERROR_OUT_OF_MEMORY;
      }
      size_t at = 0;
      for (Piece& piece : mPieces) {
        PodCopy(text + at, piece.mText, piece.mLength);
        at += piece.mLength;
        js_free(piece.mText);
      }
    }
    mPieces.Clear();
    *aText = text;
    *aLength = mLength;
    mLength = 0;
    return NS_OK;
  }

  void Clear()
  {
    for (Piece& piece : mPieces) {
      js_free(piece.mText);
    }
    mPieces.Clear();
    mLength = 0;
  }

private:
  ScriptTextBuffer(const ScriptTextBuffer&) = delete;
  ScriptTextBuffer& operator=(const ScriptTextBuffer&) = delete;

  struct Piece
  {
    char16_t* mText;
    size_t mLength;
    size_t mCapacity;
  };

  // A megabyte: the allocator gives such a one back to the system at once.
  static constexpr size_t kLargePiece = 512 * 1024;

  AutoTArray<Piece, 1> mPieces;
  size_t mLength;
};

} // namespace dom
} // namespace mozilla

#endif // mozilla_dom_ScriptTextBuffer_h
