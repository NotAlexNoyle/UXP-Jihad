/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WEBRTC_MODULES_VIDEO_CAPTURE_LINUX_VIDEO_CAPTURE_JIHAD_H_
#define WEBRTC_MODULES_VIDEO_CAPTURE_LINUX_VIDEO_CAPTURE_JIHAD_H_

// Jihad (T-787): the HP TouchPad's camera for the pages.
//
// The camera's node (/dev/video0) speaks Qualcomm's own dialect, which HP's
// libraries know and Video4Linux does not. webOS's GStreamer has the camera as
// "camsrc". It runs in a process of its own with the system's libraries (the
// browser brings its own C library), started when a page has been given the
// camera and ended with it, and writes the pictures (NV12) into a pipe.
//
// The camera sits turned in the tablet: a picture is turned by its angle and by
// how the tablet is held, so that what is up stays up. Upright it is 480 wide
// and 640 high, as a telephone's.
//
// $JIHAD_CAMERA_COMMAND, for tests: a shell command in the place of GStreamer
// that writes such pictures of $WIDTH x $HEIGHT. $JIHAD_CAMERA_ANGLE: the
// camera's angle in degrees (a test's camera has none unless told).

#include <pthread.h>
#include <sys/types.h>

#include "webrtc/modules/video_capture/device_info_impl.h"
#include "webrtc/modules/video_capture/video_capture_impl.h"

namespace webrtc
{
namespace videocapturemodule
{

// Whether this is a device with that camera (or a test's).
bool JihadCameraIsHere();

class DeviceInfoJihad : public DeviceInfoImpl
{
public:
    explicit DeviceInfoJihad(const int32_t id);
    virtual ~DeviceInfoJihad();
    virtual uint32_t NumberOfDevices();
    virtual int32_t GetDeviceName(
        uint32_t deviceNumber,
        char* deviceNameUTF8,
        uint32_t deviceNameLength,
        char* deviceUniqueIdUTF8,
        uint32_t deviceUniqueIdUTF8Length,
        char* productUniqueIdUTF8 = 0,
        uint32_t productUniqueIdUTF8Length = 0,
        pid_t* pid = 0);
    virtual int32_t CreateCapabilityMap(const char* deviceUniqueIdUTF8);
    virtual int32_t DisplayCaptureSettingsDialogBox(
        const char*, const char*, void*, uint32_t, uint32_t) { return -1; }
    virtual int32_t Init();
};

class VideoCaptureModuleJihad : public VideoCaptureImpl
{
public:
    explicit VideoCaptureModuleJihad(const int32_t id);
    virtual ~VideoCaptureModuleJihad();
    int32_t Init(const char* deviceUniqueId);
    virtual int32_t StartCapture(const VideoCaptureCapability& capability);
    virtual int32_t StopCapture();
    virtual bool CaptureStarted();
    virtual int32_t CaptureSettings(VideoCaptureCapability& settings);

private:
    static void* ReaderMain(void* self);
    void Read();
    bool StartHelper();
    void EndHelper();

    pthread_t _reader;
    bool _readerRuns;
    int _stop[2];       // a byte in it ends the reader
    int _pictures;      // the helper's stdout
    pid_t _helper;
    VideoCaptureCapability _settings;
};

}  // namespace videocapturemodule
}  // namespace webrtc

#endif  // WEBRTC_MODULES_VIDEO_CAPTURE_LINUX_VIDEO_CAPTURE_JIHAD_H_
