/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// data implementation

#include "nsDataChannel.h"

#include "mozilla/Base64.h"
#include "nsIOService.h"
#include "nsDataHandler.h"
#include "nsIPipe.h"
#include "nsIInputStream.h"
#include "nsIOutputStream.h"
#include "nsEscape.h"
#include "nsReadableUtils.h"
#include <algorithm>

using namespace mozilla;
using namespace mozilla::net;

// Jihad (T-666): what nsCString::StripWhitespace() takes out, looked for
// before a copy is made to take it out of.
static bool
IsPrintableASCII(const nsACString& aData)
{
    const char* p = aData.BeginReading();
    const char* end = aData.EndReading();
    for (; p < end; ++p) {
        if (*p <= ' ' || *p == 0x7f || (*p & 0x80))
            return false;
    }
    return true;
}

static bool
HasWhitespace(const nsACString& aData)
{
    const char* p = aData.BeginReading();
    const char* end = aData.EndReading();
    for (; p < end; ++p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '\f')
            return true;
    }
    return false;
}

nsresult
nsDataChannel::OpenContentStream(bool async, nsIInputStream **result,
                                 nsIChannel** channel)
{
    NS_ENSURE_TRUE(URI(), NS_ERROR_NOT_INITIALIZED);

    nsresult rv;

    // Jihad (T-666): a large data: address was copied five times on its way
    // to the pipe: the spec, its escaped copy (GetAsciiSpec), the data part,
    // the decoded data, and the pipe's segments. For EaglercraftX's 12.27 MB
    // address that was 55 MB at once, on top of the URI itself. Now: the spec
    // once, the data read in place, and base64 decoded into the pipe a piece
    // at a time.
    nsCString spec;
    rv = URI()->GetSpec(spec);
    if (NS_FAILED(rv)) return rv;
    if (!IsPrintableASCII(spec)) {
        // GetAsciiSpec() escapes what is not ASCII, and with it the control
        // characters, the space and DEL.
        rv = URI()->GetAsciiSpec(spec);
        if (NS_FAILED(rv)) return rv;
    }

    nsCString contentType, contentCharset;
    nsDependentCSubstring data;
    bool lBase64;
    rv = nsDataHandler::ParseURI(spec, contentType, &contentCharset,
                                 lBase64, nullptr, &data);
    if (NS_FAILED(rv))
        return rv;

    // The data is copied only when there is something in it to change: an
    // escape to undo, or white space in base64 (which is only an escaped
    // space; other spaces are stripped in NewURI).
    nsCString dataBuffer;
    if (data.FindChar('%') != kNotFound ||
        (lBase64 && HasWhitespace(data))) {
        if (!dataBuffer.Assign(data, mozilla::fallible))
            return NS_ERROR_OUT_OF_MEMORY;
        NS_UnescapeURL(dataBuffer);
        if (lBase64) {
            dataBuffer.StripWhitespace();
        }
        data.Rebind(dataBuffer, 0);
    }

    nsCOMPtr<nsIInputStream> bufInStream;
    nsCOMPtr<nsIOutputStream> bufOutStream;

    // create an unbounded pipe.
    rv = NS_NewPipe(getter_AddRefs(bufInStream),
                    getter_AddRefs(bufOutStream),
                    nsIOService::gDefaultSegmentSize,
                    UINT32_MAX,
                    async, true);
    if (NS_FAILED(rv))
        return rv;

    uint32_t contentLen = 0;
    if (lBase64) {
        const uint32_t dataLen = data.Length();
        // A multiple of four characters decodes on its own as long as no
        // padding is inside it, so data whose only '=' are its last two
        // characters can be decoded in pieces. Anything else goes through
        // whole, as it always did.
        static const uint32_t kPiece = 256 * 1024;
        int32_t pad = data.FindChar('=');
        bool inPieces = dataLen > kPiece &&
                        (pad == kNotFound || uint32_t(pad) + 2 >= dataLen);
        if (inPieces) {
            nsAutoCString decoded;
            for (uint32_t at = 0; at < dataLen; at += kPiece) {
                uint32_t n = std::min(kPiece, dataLen - at);
                rv = Base64Decode(Substring(data, at, n), decoded);
                NS_ENSURE_SUCCESS(rv, rv);
                uint32_t written = 0;
                rv = bufOutStream->Write(decoded.get(), decoded.Length(), &written);
                if (NS_FAILED(rv))
                    return rv;
                contentLen += written;
            }
        } else {
            int32_t resultLen = 0;
            if (dataLen >= 1 && data[dataLen-1] == '=') {
                if (dataLen >= 2 && data[dataLen-2] == '=')
                    resultLen = dataLen-2;
                else
                    resultLen = dataLen-1;
            } else {
                resultLen = dataLen;
            }
            resultLen = ((resultLen * 3) / 4);

            nsAutoCString decodedData;
            rv = Base64Decode(data, decodedData);
            NS_ENSURE_SUCCESS(rv, rv);
            rv = bufOutStream->Write(decodedData.get(), resultLen, &contentLen);
        }
    } else {
        rv = bufOutStream->Write(data.BeginReading(), data.Length(), &contentLen);
    }
    if (NS_FAILED(rv))
        return rv;

    SetContentType(contentType);
    SetContentCharset(contentCharset);
    mContentLength = contentLen;

    bufInStream.forget(result);

    return NS_OK;
}
