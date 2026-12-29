/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsPicoService.h"

#include "SharedBuffer.h"
#include "mozilla/dom/nsSpeechTask.h"
#include "mozilla/dom/nsSynthVoiceRegistry.h"
#include "nsComponentManagerUtils.h"
#include "nsDirectoryServiceDefs.h"
#include "nsDirectoryServiceUtils.h"
#include "nsIFile.h"
#include "nsIObserverService.h"
#include "mozilla/Services.h"
#include "nsPrintfCString.h"
#include "nsServiceManagerUtils.h"

#include <algorithm>
#include <dlfcn.h>

// What pico_getData says while it has more for the text it was given, and its lengths
#define PICO_STEP_BUSY 201
#define PICO_RETSTRINGSIZE 200
#define PICO_MAX_CHUNK_SIZE 128

// One voice at a time: its two files (1.4 MB at most) and what the synthesiser works in
#define PICO_MEM_SIZE 2500000
#define PICO_VOICE_NAME "pico"
#define PICO_SAMPLE_RATE 16000

// Samples in the first piece of sound (soon to be heard) and in the others; seconds of sound made ahead of what was played
#define FIRST_PIECE 1600
#define PIECE 8000
#define AHEAD_MOST 10.0
#define AHEAD_LEAST 5.0

// Steps without a sample after which a text is given up, and milliseconds of quiet after which all is let go
#define STEPS_AT_MOST 200000
#define QUIET_MS 30000

namespace mozilla {
namespace dom {

StaticRefPtr<nsPicoService> nsPicoService::sSingleton;

// The library. Used by the speech thread alone.
struct PicoApi
{
  typedef signed int Status;
  typedef char String[PICO_RETSTRINGSIZE];

  Status (*initialize)(void*, uint32_t, pico_System*);
  Status (*terminate)(pico_System*);
  Status (*loadResource)(pico_System, const char*, pico_Resource*);
  Status (*unloadResource)(pico_System, pico_Resource*);
  Status (*getResourceName)(pico_System, pico_Resource, String);
  Status (*createVoiceDefinition)(pico_System, const char*);
  Status (*addResourceToVoiceDefinition)(pico_System, const char*, const char*);
  Status (*releaseVoiceDefinition)(pico_System, const char*);
  Status (*newEngine)(pico_System, const char*, pico_Engine*);
  Status (*disposeEngine)(pico_System, pico_Engine*);
  Status (*putTextUtf8)(pico_Engine, const char*, int16_t, int16_t*);
  Status (*getData)(pico_Engine, void*, int16_t, int16_t*, int16_t*);

  void* mLibrary;

  bool Open(const char* aPath)
  {
    if (mLibrary) {
      return true;
    }
    mLibrary = dlopen(aPath, RTLD_NOW | RTLD_LOCAL);
    if (!mLibrary) {
      fprintf(stderr, "[jihad] no speech: %s\n", dlerror());
      return false;
    }
    bool all = true;
#define GET(name) all = (*(void**)(&name) = dlsym(mLibrary, "pico_" #name)) && all
    GET(initialize); GET(terminate); GET(loadResource); GET(unloadResource);
    GET(getResourceName); GET(createVoiceDefinition);
    GET(addResourceToVoiceDefinition); GET(releaseVoiceDefinition);
    GET(newEngine); GET(disposeEngine); GET(putTextUtf8); GET(getData);
#undef GET
    if (!all) {
      Close();
    }
    return all;
  }

  void Close()
  {
    if (mLibrary) {
      dlclose(mLibrary);
      mLibrary = nullptr;
    }
  }
};

static PicoApi sPico;

class PicoVoice final
{
public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(PicoVoice)

  nsCString mLibrary;
  nsCString mTa;
  nsCString mSg;

private:
  ~PicoVoice() {}
};

// One text on its way to be heard
class PicoJob final : public Runnable,
                      public nsISpeechTaskCallback
{
public:
  NS_DECL_ISUPPORTS_INHERITED
  NS_DECL_NSISPEECHTASKCALLBACK

  PicoJob(nsPicoService* aService, PicoVoice* aVoice, const nsACString& aText,
          nsISpeechTask* aTask)
    : mService(aService)
    , mVoice(aVoice)
    , mText(aText)
    , mTask(aTask)
    , mMonitor("PicoJob")
    , mCancelled(false)
    , mPaused(false)
    , mMade(0)
    , mTakenBack(false)
  {}

  NS_IMETHOD Run() override;

  // Main thread: nothing more of this text
  void Drop()
  {
    MOZ_ASSERT(NS_IsMainThread());
    {
      MonitorAutoLock lock(mMonitor);
      mCancelled = true;
      lock.Notify();
    }
    nsCOMPtr<nsISpeechTask> task = mTask.forget();
  }

private:
  ~PicoJob() { MOZ_ASSERT(!mTask); }

  bool Cancelled()
  {
    MonitorAutoLock lock(mMonitor);
    return mCancelled;
  }

  double Played() // mMonitor is held
  {
    TimeDuration played = mPlayed;
    if (!mSince.IsNull()) {
      played += TimeStamp::Now() - mSince;
    }
    return played.ToSeconds();
  }

  bool Synthesize();
  bool Hand(RefPtr<SharedBuffer>& aSound, uint32_t aSamples);
  void Heard(SharedBuffer* aSound, uint32_t aSamples);
  void Finish(bool aWell);

  RefPtr<nsPicoService> mService;
  RefPtr<PicoVoice> mVoice;
  nsCString mText;
  nsCOMPtr<nsISpeechTask> mTask; // the main thread's own

  Monitor mMonitor;
  bool mCancelled;
  bool mPaused;
  TimeStamp mSince; // when the sound that is running began or was taken up again
  TimeDuration mPlayed; // what was heard before that

  uint64_t mMade; // samples; the speech thread's own

public:
  // Main thread, once all of it is made: seconds of its sound still to come; 0 when it is over or was taken back,
  // less than 0 while it is paused (nobody knows how long)
  double Left()
  {
    MonitorAutoLock lock(mMonitor);
    if (mTakenBack) {
      return 0;
    }
    double left = double(mMade) / PICO_SAMPLE_RATE - Played();
    return left <= 0 ? 0 : mPaused ? -1 : left;
  }

private:
  bool mTakenBack; // under mMonitor
};

NS_IMPL_ISUPPORTS_INHERITED(PicoJob, Runnable, nsISpeechTaskCallback)

NS_IMETHODIMP
PicoJob::Run()
{
  MOZ_ASSERT(!NS_IsMainThread());
  bool well = false;
  if (!Cancelled()) {
    well = mService->LoadEngine(mVoice) && Synthesize();
  }
  RefPtr<PicoJob> self = this;
  NS_DispatchToMainThread(NS_NewRunnableFunction([self, well] { self->Finish(well); }));
  return NS_OK;
}

bool
PicoJob::Synthesize()
{
  const char* text = mText.get();
  uint32_t left = mText.Length() + 1; // the 0 at the end says that no more comes
  RefPtr<SharedBuffer> sound = SharedBuffer::Create(PIECE * sizeof(int16_t));
  uint32_t bytes = 0;
  uint32_t quiet = 0;

  while (left) {
    int16_t taken = 0;
    if (sPico.putTextUtf8(mService->mEngine, text, int16_t(std::min<uint32_t>(left, 1000)), &taken) < 0) {
      return false;
    }
    text += taken;
    left -= taken;

    PicoApi::Status status;
    do {
      int16_t got = 0, type = 0;
      status = sPico.getData(mService->mEngine, static_cast<uint8_t*>(sound->Data()) + bytes,
                             PICO_MAX_CHUNK_SIZE, &got, &type);
      if (status < 0) {
        return false;
      }
      bytes += got;
      quiet = got ? 0 : quiet + 1;
      if (quiet > STEPS_AT_MOST) {
        return false;
      }
      if (bytes >= (mMade ? PIECE : FIRST_PIECE) * sizeof(int16_t) - PICO_MAX_CHUNK_SIZE) {
        if (!Hand(sound, bytes / sizeof(int16_t))) {
          return true; // taken back
        }
        bytes = 0;
        sound = SharedBuffer::Create(PIECE * sizeof(int16_t));
      } else if (!(quiet % 256) && Cancelled()) {
        return true;
      }
    } while (status == PICO_STEP_BUSY);
  }

  if (!bytes && !mMade) {
    // Nothing in it can be spoken. A moment of silence, so that it begins and ends like any other.
    bytes = FIRST_PIECE * sizeof(int16_t);
    memset(sound->Data(), 0, bytes);
  }
  if (bytes) {
    Hand(sound, bytes / sizeof(int16_t));
  }
  return true;
}

// Hands a piece over, and rests while enough is made. False: the text was taken back.
bool
PicoJob::Hand(RefPtr<SharedBuffer>& aSound, uint32_t aSamples)
{
  RefPtr<PicoJob> self = this;
  RefPtr<SharedBuffer> sound = aSound.forget();
  NS_DispatchToMainThread(NS_NewRunnableFunction([self, sound, aSamples] { self->Heard(sound, aSamples); }));
  mMade += aSamples;

  MonitorAutoLock lock(mMonitor);
  if (double(mMade) / PICO_SAMPLE_RATE - Played() > AHEAD_MOST) {
    while (!mCancelled) {
      double over = double(mMade) / PICO_SAMPLE_RATE - Played() - AHEAD_LEAST;
      if (over <= 0) {
        break;
      }
      lock.Wait(mSince.IsNull() ? PR_INTERVAL_NO_TIMEOUT : PR_MillisecondsToInterval(uint32_t(over * 1000) + 10));
    }
  }
  return !mCancelled;
}

void
PicoJob::Heard(SharedBuffer* aSound, uint32_t aSamples)
{
  MOZ_ASSERT(NS_IsMainThread());
  if (!mTask) {
    return;
  }
  {
    MonitorAutoLock lock(mMonitor);
    if (mSince.IsNull() && !mPaused) {
      mSince = TimeStamp::Now();
      lock.Notify();
    }
  }
  if (NS_FAILED(mTask->SendAudioNative(static_cast<int16_t*>(aSound->Data()), aSamples))) {
    Drop();
  }
}

void
PicoJob::Finish(bool aWell)
{
  MOZ_ASSERT(NS_IsMainThread());
  if (mTask) {
    nsCOMPtr<nsISpeechTask> task = mTask;
    if (aWell) {
      task->SendAudioNative(nullptr, 0);
    } else {
      task->DispatchError(0, 0);
    }
    Drop();
  }
  mService->Over(this);
}

NS_IMETHODIMP
PicoJob::OnPause()
{
  MonitorAutoLock lock(mMonitor);
  if (!mPaused) {
    mPaused = true;
    if (!mSince.IsNull()) {
      mPlayed += TimeStamp::Now() - mSince;
      mSince = TimeStamp();
    }
    lock.Notify();
  }
  return NS_OK;
}

NS_IMETHODIMP
PicoJob::OnResume()
{
  MonitorAutoLock lock(mMonitor);
  if (mPaused) {
    mPaused = false;
    mSince = TimeStamp::Now();
    lock.Notify();
  }
  return NS_OK;
}

NS_IMETHODIMP
PicoJob::OnCancel()
{
  {
    MonitorAutoLock lock(mMonitor);
    mTakenBack = true;
  }
  Drop();
  mService->Rest(); // (where this was the last sound, quiet begins now)
  return NS_OK;
}

NS_IMETHODIMP
PicoJob::OnVolumeChanged(float aVolume)
{
  return NS_OK; // the task turns its own sound up and down
}

// The text as the synthesiser can read it. Nothing of a page's text may be a mark to it: a "<" never gets through.
static void
Readable(const nsAString& aText, nsACString& aOut)
{
  nsAutoString in(aText);
  in.Trim(" \t\r\n");
  bool markup = StringBeginsWith(in, NS_LITERAL_STRING("<?xml")) || StringBeginsWith(in, NS_LITERAL_STRING("<speak"));
  nsAutoString out;
  out.SetCapacity(in.Length() + in.Length() / 64 + 8);
  // What has no end for longer than any word has is no word: the synthesiser's buffers are made for 255 letters. A
  // space goes in as the text is written out, once through. (It was put in afterwards, and each one moved all the
  // text behind it.)
  uint32_t run = 0;
  auto put = [&out, &run](char16_t aLetter) {
    if (aLetter == ' ' || aLetter == '\n') {
      run = 0;
    } else if (++run == 80) {
      out.Append(' ');
      run = 1;
    }
    out.Append(aLetter);
  };
  bool inMark = false;
  for (uint32_t i = 0; i < in.Length(); i++) {
    char16_t c = in[i];
    if (markup) { // SSML: read what stands between its marks
      if (c == '<') {
        inMark = true;
        put(' ');
      }
      if (inMark) {
        inMark = c != '>';
        continue;
      }
    }
    if (c == '<' || (c < 0x20 && c != '\n') || (c >= 0x7F && c <= 0xA0) || (c >= 0x2000 && c <= 0x200A) ||
        c == 0x202F || c == 0x205F || c == 0x3000 || c == 0x2022 || (c >= 0xD800 && c <= 0xDFFF)) {
      put(' ');
    } else if (c == 0xAD || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || c == 0x2060 ||
               c == 0xFEFF || (c >= 0xFE00 && c <= 0xFE0F)) {
      continue;
    } else if (c == 0x2018 || c == 0x2019 || c == 0x201B || c == 0x02BC || c == 0x2032) {
      put('\'');
    } else if ((c >= 0x201C && c <= 0x201F) || c == 0x201A || c == 0xAB || c == 0xBB) {
      put('"');
    } else if (c == 0x2010 || c == 0x2011) {
      put('-');
    } else if (c >= 0x2012 && c <= 0x2015) {
      put(' ');
      put('-');
      put(' ');
    } else if (c == 0x2026) {
      put('.');
      put('.');
      put('.');
    } else if (c == 0xFB01) {
      put('f');
      put('i');
    } else if (c == 0xFB02) {
      put('f');
      put('l');
    } else {
      put(c);
    }
  }
  CopyUTF16toUTF8(out, aOut);
}

// nsPicoService

NS_IMPL_ISUPPORTS(nsPicoService, nsIObserver, nsISpeechService, nsITimerCallback)

nsPicoService::nsPicoService()
  : mAsked(false)
  , mEnded(false)
  , mSystem(nullptr)
  , mEngine(nullptr)
  , mTa(nullptr)
  , mSg(nullptr)
  , mTurn(0)
{
}

nsPicoService::~nsPicoService()
{
}

NS_IMETHODIMP
nsPicoService::Observe(nsISupports* aSubject, const char* aTopic, const char16_t* aData)
{
  MOZ_ASSERT(NS_IsMainThread());
  if (!strcmp(aTopic, "speech-synth-started")) {
    AddVoices();
  } else if (!strcmp(aTopic, "xpcom-shutdown-threads")) {
    End();
  }
  return NS_OK;
}

void
nsPicoService::AddVoices()
{
  static const struct { const char* lang; const char* ta; const char* sg; const char* name; } kVoices[] = {
    { "it-IT", "it-IT_ta.bin", "it-IT_cm0_sg.bin", "Pico Italian" },
    { "fr-FR", "fr-FR_ta.bin", "fr-FR_nk0_sg.bin", "Pico French" },
    { "es-ES", "es-ES_ta.bin", "es-ES_zl0_sg.bin", "Pico Spanish" },
    { "de-DE", "de-DE_ta.bin", "de-DE_gl0_sg.bin", "Pico German" },
    { "en-GB", "en-GB_ta.bin", "en-GB_kh0_sg.bin", "Pico English (United Kingdom)" },
    { "en-US", "en-US_ta.bin", "en-US_lh0_sg.bin", "Pico English (United States)" }
  };

  if (mAsked) {
    return;
  }
  mAsked = true;

  nsCOMPtr<nsIFile> dir;
  if (NS_FAILED(NS_GetSpecialDirectory(NS_GRE_DIR, getter_AddRefs(dir))) ||
      NS_FAILED(dir->AppendNative(NS_LITERAL_CSTRING("speech")))) {
    return;
  }
  auto file = [&dir](const char* aName, nsACString& aPath) -> bool {
    nsCOMPtr<nsIFile> f;
    bool there = false;
    return NS_SUCCEEDED(dir->Clone(getter_AddRefs(f))) && NS_SUCCEEDED(f->AppendNative(nsDependentCString(aName))) &&
           NS_SUCCEEDED(f->Exists(&there)) && there && NS_SUCCEEDED(f->GetNativePath(aPath));
  };

  nsAutoCString library;
  if (!file("libttspico.so", library)) {
    return;
  }
  nsCOMPtr<nsIObserverService> obs = services::GetObserverService();
  if (obs) {
    obs->AddObserver(this, "xpcom-shutdown-threads", false);
  }

  nsSynthVoiceRegistry* registry = nsSynthVoiceRegistry::GetInstance();
  for (const auto& v : kVoices) {
    RefPtr<PicoVoice> voice = new PicoVoice();
    voice->mLibrary = library;
    if (!file(v.ta, voice->mTa) || !file(v.sg, voice->mSg)) {
      continue;
    }
    NS_ConvertASCIItoUTF16 lang(v.lang);
    nsAutoString uri(NS_LITERAL_STRING("urn:moz-tts:pico:"));
    uri.Append(lang);
    // "true": its texts wait for each other, also those of two pages
    if (NS_SUCCEEDED(registry->AddVoice(this, uri, NS_ConvertASCIItoUTF16(v.name), lang, true, true))) {
      mVoices.Put(uri, voice);
      if (!strcmp(v.lang, "en-US")) {
        registry->SetDefaultVoice(uri, true);
      }
    }
  }
}

NS_IMETHODIMP
nsPicoService::Speak(const nsAString& aText, const nsAString& aUri, float aVolume,
                     float aRate, float aPitch, nsISpeechTask* aTask)
{
  MOZ_ASSERT(NS_IsMainThread());
  RefPtr<PicoVoice> voice = mVoices.GetWeak(aUri);
  if (NS_WARN_IF(!voice) || mEnded) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  if (!mThread) {
    nsresult rv = NS_NewNamedThread("Speech", getter_AddRefs(mThread));
    NS_ENSURE_SUCCESS(rv, rv);
  }
  if (mTimer) {
    mTimer->Cancel();
  }
  mTurn++;
  mLast = nullptr;

  nsAutoCString text;
  Readable(aText, text);
  nsAutoCString marked;
  marked.AppendPrintf("<pitch level=\"%d\"><speed level=\"%d\">",
                      int(std::min(std::max(50.0f, aPitch * 100), 200.0f)),
                      int(std::min(std::max(20.0f, aRate * 100), 500.0f)));
  marked.Append(text);
  marked.AppendLiteral("</speed></pitch>");

  RefPtr<PicoJob> job = new PicoJob(this, voice, marked, aTask);
  nsresult rv = aTask->Setup(job, 1, PICO_SAMPLE_RATE, 2);
  if (NS_SUCCEEDED(rv)) {
    mJob = job;
    rv = mThread->Dispatch(job, NS_DISPATCH_NORMAL);
  }
  if (NS_FAILED(rv)) {
    job->Drop();
  }
  return rv;
}

NS_IMETHODIMP
nsPicoService::GetServiceType(SpeechServiceType* aServiceType)
{
  *aServiceType = nsISpeechService::SERVICETYPE_DIRECT_AUDIO;
  return NS_OK;
}

// A job has nothing more to do
void
nsPicoService::Over(PicoJob* aJob)
{
  if (mJob == aJob) {
    mJob = nullptr;
  }
  if (mJob || mEnded) {
    return;
  }
  mLast = aJob;
  Rest();
}

NS_IMETHODIMP
nsPicoService::Notify(nsITimer* aTimer)
{
  if (mJob || mEnded || !mThread) {
    return NS_OK;
  }
  if (mLast && mLast->Left() != 0) {
    Rest(); // still heard, or paused: quiet has not begun
    return NS_OK;
  }
  mLast = nullptr;
  // The voice is let go of on its own thread, and then the thread too, if nothing has come for it meanwhile.
  RefPtr<nsPicoService> self = this;
  uint32_t turn = mTurn;
  mThread->Dispatch(NS_NewRunnableFunction([self, turn] {
    self->UnloadEngine();
    NS_DispatchToMainThread(NS_NewRunnableFunction([self, turn] { self->Retire(turn); }));
  }), NS_DISPATCH_NORMAL);
  return NS_OK;
}

void
nsPicoService::End()
{
  MOZ_ASSERT(NS_IsMainThread());
  if (mEnded) {
    return;
  }
  mEnded = true;
  if (mTimer) {
    mTimer->Cancel();
    mTimer = nullptr;
  }
  if (mJob) {
    RefPtr<PicoJob> job = mJob.forget();
    job->Drop();
  }
  mLast = nullptr;
  if (mThread) {
    mThread->Dispatch(NewRunnableMethod(this, &nsPicoService::UnloadEngine), NS_DISPATCH_NORMAL);
    mThread->Shutdown();
    mThread = nullptr;
  }
}

// An engine that has read nothing yet, on this voice
bool
nsPicoService::LoadEngine(PicoVoice* aVoice)
{
  MOZ_ASSERT(!NS_IsMainThread());
  if (mLoaded == aVoice) {
    sPico.disposeEngine(mSystem, &mEngine);
    mEngine = nullptr;
    if (sPico.newEngine(mSystem, PICO_VOICE_NAME, &mEngine) >= 0) {
      return true;
    }
  }

  UnloadEngine();
  if (!sPico.Open(aVoice->mLibrary.get())) {
    return false;
  }
  mMemory = MakeUnique<uint8_t[]>(PICO_MEM_SIZE);
  PicoApi::String ta, sg;
  bool well = sPico.initialize(mMemory.get(), PICO_MEM_SIZE, &mSystem) >= 0 &&
              sPico.loadResource(mSystem, aVoice->mTa.get(), &mTa) >= 0 &&
              sPico.loadResource(mSystem, aVoice->mSg.get(), &mSg) >= 0 &&
              sPico.createVoiceDefinition(mSystem, PICO_VOICE_NAME) >= 0 &&
              sPico.getResourceName(mSystem, mTa, ta) >= 0 &&
              sPico.addResourceToVoiceDefinition(mSystem, PICO_VOICE_NAME, ta) >= 0 &&
              sPico.getResourceName(mSystem, mSg, sg) >= 0 &&
              sPico.addResourceToVoiceDefinition(mSystem, PICO_VOICE_NAME, sg) >= 0 &&
              sPico.newEngine(mSystem, PICO_VOICE_NAME, &mEngine) >= 0;
  if (!well) {
    fprintf(stderr, "[jihad] no speech: a voice cannot be loaded\n");
    UnloadEngine();
    return false;
  }
  mLoaded = aVoice;
  return true;
}

void
nsPicoService::UnloadEngine()
{
  mLoaded = nullptr;
  if (mSystem) {
    if (mEngine) {
      sPico.disposeEngine(mSystem, &mEngine);
    }
    sPico.releaseVoiceDefinition(mSystem, PICO_VOICE_NAME);
    if (mSg) {
      sPico.unloadResource(mSystem, &mSg);
    }
    if (mTa) {
      sPico.unloadResource(mSystem, &mTa);
    }
    sPico.terminate(&mSystem);
  }
  mSystem = nullptr;
  mEngine = nullptr;
  mSg = nullptr;
  mTa = nullptr;
  mMemory = nullptr;
  sPico.Close();
}

already_AddRefed<nsPicoService>
nsPicoService::GetInstanceForService()
{
  MOZ_ASSERT(NS_IsMainThread());
  if (!sSingleton) {
    sSingleton = new nsPicoService();
  }
  RefPtr<nsPicoService> service = sSingleton.get();
  return service.forget();
}

void
nsPicoService::Shutdown()
{
  sSingleton = nullptr;
}

// Quiet is counted from the end of the last text's sound: up to ten seconds of it are made ahead, and a paused one
// stands as long as its page likes. The timer comes when the quiet is over, or looks again.
void
nsPicoService::Rest()
{
  MOZ_ASSERT(NS_IsMainThread());
  if (mJob || mEnded) {
    return;
  }
  double left = mLast ? mLast->Left() : 0;
  if (!mTimer) {
    mTimer = do_CreateInstance(NS_TIMER_CONTRACTID);
  }
  if (mTimer) {
    mTimer->InitWithCallback(this, left < 0 ? QUIET_MS : QUIET_MS + uint32_t(left * 1000),
                             nsITimer::TYPE_ONE_SHOT);
  }
}

// The speech thread has let go of the voice and has nothing more to do: it ends, unless a text came meanwhile (the
// next one makes a thread again). Nothing of the speech stays behind then but the list of voices.
void
nsPicoService::Retire(uint32_t aTurn)
{
  MOZ_ASSERT(NS_IsMainThread());
  if (mEnded || mJob || !mThread || aTurn != mTurn) {
    return;
  }
  nsCOMPtr<nsIThread> thread = mThread.forget();
  thread->AsyncShutdown();
}

} // namespace dom
} // namespace mozilla
