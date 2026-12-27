/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Jihad Browser — the engine's end of the way to the decryption helper (CdmWire.h): it starts the helper, hands out places in the shared memory, sends and
 * reads whole messages. Plain C++, so that the test driver (tools/host/widevine/cdm-drive.cc) stands on the very code the engine uses. One thread uses one, but that Wait() and Next() may be
 * another's; End() only when both have stopped.
 */
#ifndef CdmWay_h
#define CdmWay_h

#include <errno.h>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include "CdmWire.h"

class CdmWay {
public:
  CdmWay() : mSocket(-1), mPid(-1), mFile(-1), mReserved(0), mMemory(nullptr), mUsed(0), mSent(0), mHeard(0), mShared(0) {}
  ~CdmWay() { End(); }

  // argv: the program with its arguments, whole paths. dir: where the shared file is made for a moment; in memory (a tmpfs). False: nothing was started.
  bool Start(const std::vector<std::string>& argv, const char* dir) {
    std::string name = std::string(dir) + "/jihad-cdm-XXXXXX";
    int memory = mkstemp(&name[0]);
    if (memory < 0) return false;
    unlink(name.c_str());
    int pair[2] = {-1, -1}; void* m = MAP_FAILED;
    if (ftruncate(memory, kCdmMemory) || (m = mmap(nullptr, kCdmMemory, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0)) == MAP_FAILED || socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
      if (m != MAP_FAILED) munmap(m, kCdmMemory);
      close(memory); return false;
    }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC); fcntl(pair[1], F_SETFD, FD_CLOEXEC); fcntl(memory, F_SETFD, FD_CLOEXEC);
    std::vector<char*> args; for (size_t i = 0; i < argv.size(); i++) args.push_back(const_cast<char*>(argv[i].c_str())); args.push_back(nullptr);
    char* none[] = {nullptr}; const int most = getdtablesize();
    const pid_t pid = fork();
    if (pid == 0) {   // only what a process of many threads may do here
      sigset_t all; sigemptyset(&all); sigprocmask(SIG_SETMASK, &all, nullptr);
      // out of the way of 3 and 4 first: either may be one of the two numbers already
      const int a = fcntl(pair[1], F_DUPFD, 10), b = fcntl(memory, F_DUPFD, 10);
      if (a < 0 || b < 0 || dup2(a, 3) < 0 || dup2(b, 4) < 0) _exit(127);
      for (int i = 5; i < most; i++) close(i);
      execve(args[0], args.data(), none);   // nothing of the daemon's environment: a library path of the engine's would name libraries of the wrong kind
      _exit(127);
    }
    close(pair[1]);
    if (pid < 0) { close(pair[0]); close(memory); munmap(m, kCdmMemory); return false; }
    mSocket = pair[0]; mPid = pid; mFile = memory; mReserved = 0; mMemory = static_cast<uint8_t*>(m);
    return true;
  }

  // The helper sees its end of the socket close and ends; the caller waits for the process (Pid()), as it does for its other children.
  void End() {
    if (mSocket >= 0) close(mSocket);
    if (mFile >= 0) close(mFile);
    if (mMemory) munmap(mMemory, kCdmMemory);
    mSocket = mFile = -1; mMemory = nullptr; mTaken.clear(); mIn.clear(); mUsed = 0;
  }

  int Socket() const { return mSocket; }
  pid_t Pid() const { return mPid; }
  uint64_t SaidBytes() const { return mSent + mHeard; }   // by the messages, both ways
  uint64_t SharedBytes() const { return mShared; } // through the memory

  // A place in the shared memory, the first that fits; null when there is none. Kept until Give().
  uint8_t* Take(uint32_t size, CdmPlace* place) {
    uint32_t at = 0; const uint32_t want = size ? (size + 15) & ~15u : 16;
    if (!mMemory || size > kCdmPictures) return nullptr;
    for (std::map<uint32_t, uint32_t>::iterator i = mTaken.begin(); i != mTaken.end() && i->first - at < want; ++i) at = i->first + i->second;
    if (want > kCdmPictures - at || !CdmReserve(mFile, &mReserved, at + want)) return nullptr;
    mTaken[at] = want; place->offset = at; place->size = size; mShared += size;
    return mMemory + at;
  }
  void Give(const CdmPlace& place) { mTaken.erase(place.offset); }
  // What an answer names: inside the place that was given for the question, or null
  const uint8_t* Look(const CdmPlace& answer, const CdmPlace& asked) const {
    const bool in = answer.offset >= asked.offset && answer.offset - asked.offset <= asked.size && answer.size <= asked.size - (answer.offset - asked.offset);
    return mMemory && in ? mMemory + answer.offset : nullptr;
  }

  // A picture's place, which is the helper's until it is given back by kCdmPictureTaken; null when it is none
  const uint8_t* LookAtPicture(const CdmPlace& p) const { return mMemory && p.offset >= kCdmPictures && p.offset <= kCdmMemory && p.size && p.size <= kCdmMemory - p.offset ? mMemory + p.offset : nullptr; }

  // Whole messages; false when the helper is gone, or for one that is too long: nothing of that is sent.
  bool Send(uint32_t what, uint32_t instance, uint32_t id, const void* a = nullptr, size_t an = 0, const void* b = nullptr, size_t bn = 0) {
    if (an > kCdmMaxMessage || bn > kCdmMaxMessage - an) return false;
    CdmHead h = {what, instance, id, uint32_t(an + bn)};
    return Put(&h, sizeof h) && Put(a, an) && Put(b, bn);
  }
  // Waits `ms` at most for something to read and takes it in; false when the helper is gone.
  bool Wait(int ms) {
    pollfd p = {mSocket, POLLIN, 0}; const int r = poll(&p, 1, ms);
    if (r <= 0) return r == 0 || errno == EINTR;
    if (mUsed) { mIn.erase(mIn.begin(), mIn.begin() + mUsed); mUsed = 0; }
    const size_t was = mIn.size(); mIn.resize(was + 16384);
    const ssize_t n = recv(mSocket, &mIn[was], 16384, 0);
    mIn.resize(was + (n > 0 ? n : 0)); mHeard += n > 0 ? n : 0;
    return n > 0 || (n < 0 && errno == EINTR);
  }
  // The next whole message that was taken in; its bytes are good until the next call. *bad: what came is not a message.
  bool Next(CdmHead* head, const uint8_t** body, bool* bad) {
    *bad = false;
    if (mIn.size() - mUsed < sizeof *head) return false;
    memcpy(head, &mIn[mUsed], sizeof *head);
    if (head->bytes > kCdmMaxMessage) { *bad = true; return false; }
    if (mIn.size() - mUsed - sizeof *head < head->bytes) return false;
    *body = mIn.data() + mUsed + sizeof *head; mUsed += sizeof *head + head->bytes;
    return true;
  }

private:
  CdmWay(const CdmWay&); CdmWay& operator=(const CdmWay&);
  bool Put(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p); mSent += n;
    while (n) {
      const ssize_t w = send(mSocket, b, n, MSG_NOSIGNAL);
      if (w < 0 && errno == EINTR) continue;
      if (w <= 0) return false;
      b += w; n -= w;
    }
    return true;
  }
  int mSocket; pid_t mPid; int mFile; uint32_t mReserved; uint8_t* mMemory;
  std::map<uint32_t, uint32_t> mTaken;   // offset -> size
  std::vector<uint8_t> mIn; size_t mUsed; uint64_t mSent, mHeard, mShared;
};

#endif
