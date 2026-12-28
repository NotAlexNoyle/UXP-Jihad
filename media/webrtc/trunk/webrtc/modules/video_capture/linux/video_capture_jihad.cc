/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "webrtc/modules/video_capture/linux/video_capture_jihad.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "webrtc/system_wrappers/interface/critical_section_wrapper.h"
#include "webrtc/system_wrappers/interface/ref_count.h"

extern char** environ;

// How many quarters clockwise the picture on the glass is turned
// (hal/fallback/FallbackScreenConfiguration.cpp).
extern "C" int JihadScreenQuarters();

namespace webrtc
{
namespace videocapturemodule
{

static const char kName[] = "Front camera";
static const char kUniqueId[] = "jihad-front-camera";
static const char kLaunch[] = "/usr/bin/gst-launch-0.10";
static const char kPlugin[] = "/usr/lib/gstreamer-0.10/libcamsrc-msm.so";

// What "camsrc" gives on the TouchPad (T-785): thirty pictures a second always.
static const struct { int width, height; } kSizes[] = { { 640, 480 }, { 320, 240 } };
static const int kRate = 30;

// The camera needs about a second to its first picture. When none comes for
// this long, the helper is started anew, a few times.
static const int kQuietMs = 6000;
static const int kStartsAtMost = 3;

static int64_t
NowMs()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

bool
JihadCameraIsHere()
{
    if (getenv("JIHAD_CAMERA_COMMAND")) {
        return true;
    }
    return access(kPlugin, R_OK) == 0 && access(kLaunch, X_OK) == 0;
}

DeviceInfoJihad::DeviceInfoJihad(const int32_t id) : DeviceInfoImpl(id) {}
DeviceInfoJihad::~DeviceInfoJihad() {}
int32_t DeviceInfoJihad::Init() { return 0; }
uint32_t DeviceInfoJihad::NumberOfDevices() { return 1; }

int32_t
DeviceInfoJihad::GetDeviceName(uint32_t deviceNumber,
                               char* deviceNameUTF8, uint32_t deviceNameLength,
                               char* deviceUniqueIdUTF8,
                               uint32_t deviceUniqueIdUTF8Length,
                               char* productUniqueIdUTF8,
                               uint32_t productUniqueIdUTF8Length, pid_t* pid)
{
    if (deviceNumber != 0 || !deviceNameUTF8 ||
        deviceNameLength < sizeof(kName) ||
        (deviceUniqueIdUTF8 && deviceUniqueIdUTF8Length < sizeof(kUniqueId))) {
        return -1;
    }
    memcpy(deviceNameUTF8, kName, sizeof(kName));
    if (deviceUniqueIdUTF8) {
        memcpy(deviceUniqueIdUTF8, kUniqueId, sizeof(kUniqueId));
    }
    if (productUniqueIdUTF8 && productUniqueIdUTF8Length) {
        productUniqueIdUTF8[0] = 0;
    }
    return 0;
}

int32_t
DeviceInfoJihad::CreateCapabilityMap(const char* deviceUniqueIdUTF8)
{
    if (!deviceUniqueIdUTF8 || strcmp(deviceUniqueIdUTF8, kUniqueId)) {
        return -1;
    }
    _captureCapabilities.clear();
    for (const auto& size : kSizes) {
        VideoCaptureCapability capability;
        capability.width = size.width;
        capability.height = size.height;
        capability.maxFPS = kRate;
        capability.rawType = kVideoNV12;
        capability.expectedCaptureDelay = 60;
        _captureCapabilities.push_back(capability);
    }
    // (the base class compares the name to know whose list this is)
    _lastUsedDeviceNameLength = strlen(kUniqueId);
    _lastUsedDeviceName =
        static_cast<char*>(realloc(_lastUsedDeviceName, sizeof(kUniqueId)));
    memcpy(_lastUsedDeviceName, kUniqueId, sizeof(kUniqueId));
    return _captureCapabilities.size();
}

VideoCaptureModuleJihad::VideoCaptureModuleJihad(const int32_t id)
    : VideoCaptureImpl(id),
      _reader(),
      _readerRuns(false),
      _pictures(-1),
      _helper(-1)
{
    _stop[0] = _stop[1] = -1;
}

VideoCaptureModuleJihad::~VideoCaptureModuleJihad()
{
    StopCapture();
}

int32_t
VideoCaptureModuleJihad::Init(const char* deviceUniqueIdUTF8)
{
    if (!deviceUniqueIdUTF8 || strcmp(deviceUniqueIdUTF8, kUniqueId)) {
        return -1;
    }
    // (the base class frees it)
    _deviceUniqueId = new char[sizeof(kUniqueId)];
    memcpy(_deviceUniqueId, kUniqueId, sizeof(kUniqueId));
    return 0;
}

int32_t
VideoCaptureModuleJihad::StartCapture(const VideoCaptureCapability& capability)
{
    int width = 0, height = 0;
    for (const auto& size : kSizes) {
        if (!width || size.width >= capability.width) {
            width = size.width;
            height = size.height;
        }
    }
    if (_readerRuns) {
        if (width == _settings.width && height == _settings.height) {
            return 0;
        }
        StopCapture();
    }
    _settings = capability;
    _settings.width = width;
    _settings.height = height;
    _settings.maxFPS = kRate;
    _settings.rawType = kVideoNV12;
    _settings.codecType = kVideoCodecUnknown;
    if (pipe2(_stop, O_CLOEXEC) != 0) {
        return -1;
    }
    if (!StartHelper()) {
        close(_stop[0]);
        close(_stop[1]);
        _stop[0] = _stop[1] = -1;
        return -1;
    }
    if (pthread_create(&_reader, nullptr, &ReaderMain, this) != 0) {
        EndHelper();
        close(_stop[0]);
        close(_stop[1]);
        _stop[0] = _stop[1] = -1;
        return -1;
    }
    _readerRuns = true;
    return 0;
}

int32_t
VideoCaptureModuleJihad::StopCapture()
{
    if (!_readerRuns) {
        return 0;
    }
    const char word = 0;
    while (write(_stop[1], &word, 1) < 0 && errno == EINTR) {
    }
    pthread_join(_reader, nullptr); // (it ends the helper)
    _readerRuns = false;
    close(_stop[0]);
    close(_stop[1]);
    _stop[0] = _stop[1] = -1;
    return 0;
}

bool VideoCaptureModuleJihad::CaptureStarted() { return _readerRuns; }

int32_t
VideoCaptureModuleJihad::CaptureSettings(VideoCaptureCapability& settings)
{
    settings = _settings;
    return 0;
}

bool
VideoCaptureModuleJihad::StartHelper()
{
    int out[2];
    if (pipe2(out, O_CLOEXEC) != 0) {
        return false;
    }
#ifdef F_SETPIPE_SZ
    fcntl(out[0], F_SETPIPE_SZ, 1 << 20); // (one picture and a half; 2.6.35 on)
#endif
    char caps[160];
    snprintf(caps, sizeof(caps),
             "video/x-raw-yuv,format=(fourcc)NV12,width=%d,height=%d,"
             "framerate=%d/1", _settings.width, _settings.height, kRate);
    std::string width = "WIDTH=" + std::to_string(_settings.width);
    std::string height = "HEIGHT=" + std::to_string(_settings.height);

    const char* test = getenv("JIHAD_CAMERA_COMMAND");
    const char* const launch[] = { kLaunch, "-q", "camsrc", "name=camera",
                                   "camera.src", "!", caps, "!", "fdsink",
                                   "fd=1", "sync=false", nullptr };
    const char* const shell[] = { "/bin/sh", "-c", test, nullptr };
    const char* const* arguments = test ? shell : launch;

    // The browser's own libraries are not the system's: nothing of ours goes
    // into the helper but the plain environment.
    std::vector<char*> environment;
    for (char** e = environ; e && *e; ++e) {
        if (strncmp(*e, "LD_", 3)) {
            environment.push_back(*e);
        }
    }
    environment.push_back(&width[0]);
    environment.push_back(&height[0]);
    environment.push_back(nullptr);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, out[1], 1);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t none, ordinary;
    sigemptyset(&none);
    sigemptyset(&ordinary);
    sigaddset(&ordinary, SIGPIPE);
    sigaddset(&ordinary, SIGINT);
    posix_spawnattr_setsigmask(&attributes, &none);
    posix_spawnattr_setsigdefault(&attributes, &ordinary);
    posix_spawnattr_setpgroup(&attributes, 0);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK |
                                              POSIX_SPAWN_SETSIGDEF |
                                              POSIX_SPAWN_SETPGROUP);
    const int r = posix_spawn(&_helper, arguments[0], &files, &attributes,
                              const_cast<char* const*>(arguments),
                              environment.data());
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&files);
    close(out[1]);
    if (r != 0) {
        fprintf(stderr, "[jihad-camera] %s: %s\n", arguments[0], strerror(r));
        close(out[0]);
        _helper = -1;
        return false;
    }
    _pictures = out[0];
    fcntl(_pictures, F_SETFL, O_NONBLOCK);
    fprintf(stderr, "[jihad-camera] opened at %dx%d (process %d)\n",
            _settings.width, _settings.height, int(_helper));
    return true;
}

void
VideoCaptureModuleJihad::EndHelper()
{
    if (_pictures >= 0) {
        close(_pictures);
        _pictures = -1;
    }
    if (_helper <= 0) {
        return;
    }
    // GStreamer gives the camera back when it is interrupted; killed outright
    // it would leave that to the kernel.
    kill(-_helper, SIGINT);
    for (int i = 0; i < 100; ++i) {
        const pid_t r = waitpid(_helper, nullptr, WNOHANG);
        if (r == _helper || (r < 0 && errno == ECHILD)) {
            _helper = -1;
            return;
        }
        if (i == 60) {
            fprintf(stderr, "[jihad-camera] process %d does not end: killed\n",
                    int(_helper));
            kill(-_helper, SIGKILL);
        }
        usleep(25000);
    }
    _helper = -1;
}

void*
VideoCaptureModuleJihad::ReaderMain(void* self)
{
    static_cast<VideoCaptureModuleJihad*>(self)->Read();
    return nullptr;
}

void
VideoCaptureModuleJihad::Read()
{
    const size_t size = size_t(_settings.width) * _settings.height * 3 / 2;
    // camsrc's own word for how the camera sits: 270 (fields of the element)
    const char* said = getenv("JIHAD_CAMERA_ANGLE");
    const int angle = said ? (atoi(said) / 90 & 3) * 90
                           : getenv("JIHAD_CAMERA_COMMAND") ? 0 : 270;
    std::vector<uint8_t> picture(size);
    size_t have = 0;
    uint32_t pictures = 0;
    int starts = 1;
    const int64_t begun = NowMs();
    int64_t last = begun;
    for (;;) {
        pollfd fds[2] = { { _stop[0], POLLIN, 0 },
                          { _pictures, POLLIN, 0 } };
        const int r = poll(fds, 2, 500);
        if (r < 0 && errno != EINTR) {
            break;
        }
        if (r > 0 && fds[0].revents) {
            break;
        }
        bool ended = false;
        if (r > 0 && fds[1].revents) {
            const ssize_t n = read(_pictures, &picture[have], size - have);
            if (n > 0) {
                have += n;
                if (have == size) {
                    have = 0;
                    last = NowMs();
                    if (!pictures++) {
                        fprintf(stderr, "[jihad-camera] the first picture after "
                                "%d ms\n", int(last - begun));
                    }
                    // The camera looks the way the glass does, so it turns
                    // with what is drawn on it.
                    const int turn = (angle + 90 * JihadScreenQuarters()) % 360;
                    SetCaptureRotation(static_cast<VideoRotation>(turn));
                    IncomingFrame(picture.data(), size, _settings, 0);
                }
                continue;
            }
            ended = n == 0 || (errno != EAGAIN && errno != EINTR);
        }
        if (ended || NowMs() - last > kQuietMs) {
            fprintf(stderr, "[jihad-camera] %s after %u pictures%s\n",
                    ended ? "the helper ended" : "no picture any more", pictures,
                    starts < kStartsAtMost ? ": started anew" : "");
            EndHelper();
            if (starts++ >= kStartsAtMost || !StartHelper()) {
                break;
            }
            have = 0;
            last = NowMs();
        }
    }
    EndHelper();
    const int64_t ms = NowMs() - begun;
    fprintf(stderr, "[jihad-camera] closed: %u pictures in %d ms\n", pictures,
            int(ms));
}

}  // namespace videocapturemodule
}  // namespace webrtc
