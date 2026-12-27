/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Jihad Browser — what the engine and the decryption helper say to each other (cavekit-cdm-helper.md R3). The two are built for different
 * floating-point conventions (the engine's soft, the helper's hard), so no field here is a floating-point number: tools/host/widevine/wire-check.py reads
 * this file with every build of the helper and refuses one. Both ends run on the same processor: the fields stand as it keeps them.
 *
 * Two ways, both the helper's from its start: descriptor 3, a stream socket for the messages; descriptor 4, a file in memory of kCdmMemory bytes that both
 * have mapped, for what is large or secret: the samples with their maps, the pictures, and the licences. Whoever sends a place in it leaves that place alone until it is
 * answered (a promise settled, a sample decrypted, a picture taken). Each end writes the file's pages itself before it uses them the first time
 * (CdmReserve): touching a mapped page that a full /tmp has no room for ends a process, a write only fails.
 *
 * A message is a CdmHead and `bytes` bytes after it: the struct named beside the message, then its strings, each as long as the struct says.
 */
#ifndef CdmWire_h
#define CdmWire_h

#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

static const uint32_t kCdmWireVersion = 3;
static const uint32_t kCdmMemory = 16 * 1024 * 1024;   // pages are taken when they are first written: a play of 480 rows with the module's decoder touches 3 MB
static const uint32_t kCdmPictures = 8 * 1024 * 1024;   // from here on the places are the helper's, for pictures; below, the engine's
static const uint32_t kCdmMaxMessage = 1024 * 1024;   // longer is not a message of ours: the way is closed

struct CdmHead {
  uint32_t what;       // one of the two lists below
  uint32_t instance;   // which of the pages' instances of the module; the engine numbers them
  uint32_t id;         // the promise, or the sample; 0 where neither is meant
  uint32_t bytes;
};

struct CdmPlace { uint32_t offset, size; };   // in the shared memory

// The file's pages up to `end` have been written; `*to` is how far they were. False: there is no room for them.
inline bool CdmReserve(int file, uint32_t* to, uint32_t end) {
  static const char none[4096] = {0};
  for (; *to < end; *to += sizeof none) if (pwrite(file, none, sizeof none, *to) != ssize_t(sizeof none)) return false;
  return true;
}

enum CdmAsk {                // the engine's
  kCdmOpen = 1,              // an instance is made and initialized: kCdmInitialized
  kCdmClose,                 // and ended: kCdmEnded, after which nothing of it comes
  kCdmCertificate,           // the certificate
  kCdmPolicy,                // CdmPolicyAsk
  kCdmCreateSession,         // CdmInit, the init data
  kCdmUpdateSession,         // CdmUpdate, the session
  kCdmCloseSession,          // the session
  kCdmDecrypt,               // CdmPlace of a CdmSample: kCdmDecrypted
  kCdmOpenDecoder,           // CdmDecoderAsk: kCdmDecoderOpened. An instance has one, for picture; a new one takes the old one's place
  kCdmDecode,                // CdmDecodeAsk: kCdmDecoded
  kCdmResetDecoder,          // CdmDecoder: what it holds is forgotten
  kCdmCloseDecoder,          // CdmDecoder
  kCdmPictureTaken,          // CdmPlace: the engine has what stood there
  kCdmPing                   // nothing: said back as it came. A helper that does not is hanging in its module
};
struct CdmDecoder { uint32_t decoder; };             // the engine numbers them too: what is meant for one that was replaced does nothing
enum CdmCodec { kCdmH264 = 1, kCdmVp8, kCdmVp9 };
struct CdmDecoderAsk { uint32_t decoder, codec, profile, width, height; };   // the profile as the stream has it: 66, 77, 100 ...; 0 to 3 of VP9's
// A sample of no bytes asks for a picture the decoder still holds. When a sample's key was missing, no later one of the same
// `run` is tried: they build on it.
struct CdmDecodeAsk { uint32_t decoder, run; CdmPlace sample; };
struct CdmPolicyAsk { uint32_t hdcpTenths; };        // 14 for 1.4, 0 for none
struct CdmInit { uint32_t type; };                   // 0 cenc, 1 keyids, 2 webm
struct CdmUpdate { CdmPlace licence; };
// In the shared memory: the sample's map, then the key's ID, the vector, `subsamples` pairs of CdmPiece, the sample
struct CdmPiece { uint32_t clear, cipher; };
struct CdmSample { uint32_t keyIdBytes, ivBytes, subsamples, bytes; int64_t time; };

enum CdmSay {                // the helper's
  kCdmReady = 101,           // CdmReadySay, the module's own version: once, before anything else
  kCdmInitialized,           // CdmFlag
  kCdmPromiseKept,           //
  kCdmPromiseStatus,         // CdmFlag: the key status
  kCdmPromiseSession,        // the session
  kCdmPromiseBroken,         // CdmBroken, the module's words
  kCdmMessage,               // CdmMessageSay, the session, the message
  kCdmKeys,                  // CdmKeysSay, the session, then for each key CdmKey and its ID
  kCdmExpiration,            // CdmExpirationSay, the session
  kCdmClosed,                // the session
  kCdmDecrypted,             // CdmDone; the bytes stand where the sample stood
  kCdmAsked,                 // CdmAskedSay: what the module asked of its host, for the tests and the log
  kCdmEnded,                 // (every place that was given with the instance's number is free)
  kCdmDecoderOpened,         // CdmFlag: the module's own status (0 is success)
  kCdmDecoded                // CdmPictureSay: kCdmPictureTaken
};
struct CdmReadySay { uint32_t wire, interface; };
struct CdmFlag { uint32_t value; };
struct CdmBroken { uint32_t exception, code; };
struct CdmMessageSay { uint32_t type, sessionBytes; };
struct CdmKeysSay { uint32_t sessionBytes, keys, newUsable; };
struct CdmKey { uint32_t status, code, idBytes; };
struct CdmExpirationSay { int64_t milliseconds; };    // since 1970; 0: it does not expire
struct CdmDone { uint32_t status; CdmPlace place; };  // the module's own status (0 is success)
struct CdmPlane { uint32_t offset, row; };            // from the picture's place; bytes from one row to the next
struct CdmPictureSay { uint32_t status, width, height; CdmPlace place; CdmPlane planes[3]; int64_t time; };   // I420; the module's own status (0 is a picture, 1: it wants more first)
struct CdmAskedSay { uint32_t call, value; };         // CdmHostCall
enum CdmHostCall { kCdmTimer = 1, kCdmOutputs, kCdmOutputProtection, kCdmStorageId, kCdmPlatformChallenge, kCdmFile, kCdmDeferredDecoder };

#endif
