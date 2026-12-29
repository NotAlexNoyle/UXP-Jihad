/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Jihad Browser: the private cards' player process and the player's two folders (T-872,
 * cavekit-private-cards.md).
 */

// WHAT THIS IS FOR
//
// The device's Flash player keeps what a movie stores (its "local shared objects", its settings, the
// signed runtime libraries it has fetched) in two folders whose names are fixed in its file:
// /var/palm/data/.macromedia and /var/palm/data/.adobe. It is told that a page is private
// (NPNVprivateModeBool) and writes there all the same: what a private card's movie stored was read by an
// ordinary card's movie, and was on the disc after the card had closed.
//
// The player cannot be given other folders, so the private cards' movies get a player process of their own
// (dom/plugins/base/nsPluginHost.cpp, JihadGetPluginFor), and that process, here, before the plugin library
// is opened, gets a view of its own of the two folders: it leaves the mount namespace it was started in,
// makes every mount it sees its own, and puts an empty file system that lives in memory over each folder.
// Nothing it mounts reaches anybody else, and all of it ends with the process. Measured on the TouchPad
// (Jihad-Browser docs/rounds/t872-2026-12-29, ns1: root, Linux 2.6.35): the sequence below works there, and
// nothing of it was seen from outside.
//
// THE MARK. The daemon says which child is the private cards' by one argument on that child's command line
// (dom/plugins/ipc/PluginProcessParent.cpp). An argument belongs to one process; a variable in the daemon's
// environment would be inherited by every child started later, the ordinary cards' player among them.
//
// IT FAILS CLOSED. A marked process that cannot make its view (any step below) says so in one line and ends
// before the plugin is loaded: the daemon sees the launch fail, and the private card's movie is not started
// (never in the ordinary player: nsPluginHost::JihadGetPluginFor).
//
// THE STORAGE. The new namespace has a copy of every mount, /media/internal among them: while webOS hands
// the storage to a PC as a USB drive it unmounts it, and a copy held here would keep the file system in use.
// This process lets go of its copy at once. What ns1 measured: a process that had left the namespace let go
// of its own copy of /media/internal (it then saw nothing there, everybody else as before), and a file of
// the browser's under /media/cryptofs, which a daemon of its own serves, was still read in it afterwards.
// What nobody has run on the device: USB drive mode entered and left while a private cards' player lives.
// That the storage is then not held is reasoning from the two measurements, and waits for that run.
//
// AS A USER. The daemon and its children run as root on the device, and a mount namespace is root's to make.
// Where this process is not root (the proof on a PC) it makes a user namespace with the mount namespace, in
// which it is root over its own mounts and nothing else; and only there may $JIHAD_PLUGIN_PRIVATE_DIRS name
// the folders (colon separated), so the proof needs no /var/palm. Root never reads that variable.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>

#ifndef CLONE_NEWNS
#define CLONE_NEWNS 0x00020000
#endif
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif
#ifndef MS_REC
#define MS_REC 16384
#endif
#ifndef MS_PRIVATE
#define MS_PRIVATE (1 << 18)
#endif
#ifndef MNT_DETACH
#define MNT_DETACH 2
#endif

#define JIHAD_PRIVATE_MARK "-jihad-private-plugin"
#define JIHAD_PRIVATE_MAX_DIRS 8
#define JIHAD_TMPFS_MAGIC 0x01021994UL
// Enough for what the private cards' movies store while their player lives (a title's saved game is
// kilobytes, a signed runtime library a megabyte or two), and a bound on what a page can make the device
// keep in memory.
#define JIHAD_PRIVATE_TMPFS "size=8m,nr_inodes=2048,mode=0700"

static const char* const kJihadPlayerDirs[] = { "/var/palm/data/.macromedia", "/var/palm/data/.adobe" };
static const char kJihadStorage[] = "/media/internal";

// One line, and the end: nothing after this may load the plugin. _exit, so that no exit handler of a
// library this process has mapped runs in a process that never started.
static void jihad_private_refuse(const char* aStep, const char* aWhat, int aErr) __attribute__((noreturn));

static void
jihad_private_refuse(const char* aStep, const char* aWhat, int aErr)
{
  fprintf(stderr, "[jihad-npapi-child] private: REFUSED, the plugin is not loaded: %s%s%s: %s\n",
          aStep, aWhat ? " " : "", aWhat ? aWhat : "", strerror(aErr));
  fflush(stderr);
  _exit(5);
}

// The entries of a folder, without "." and ".."; -1 when it cannot be read.
static int
jihad_private_entries(const char* aDir)
{
  DIR* d = opendir(aDir);
  struct dirent* e;
  int n = 0;
  if (!d) {
    return -1;
  }
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
      continue;
    }
    n++;
  }
  closedir(d);
  return n;
}

static int
jihad_private_write(const char* aPath, const char* aText)
{
  const size_t len = strlen(aText);
  ssize_t n;
  int err;
  int fd = open(aPath, O_WRONLY);
  if (fd < 0) {
    return -1;
  }
  n = write(fd, aText, len);
  err = n < 0 ? errno : EIO;
  close(fd);
  if (n != (ssize_t)len) {
    errno = err;
    return -1;
  }
  return 0;
}

// How many mounts this process sees at aDir; -1 when the list cannot be read.
static int
jihad_private_mounted(const char* aDir)
{
  // Read by hand: this program is linked with the engine's hidden visibility, under which <mntent.h>'s
  // functions are not found. A line is "device place type options 0 0", and a space inside a name is written
  // as \040, so the place is what stands between the first two spaces.
  FILE* m = fopen("/proc/self/mounts", "r");
  const size_t want = strlen(aDir);
  char line[1024];
  int n = 0;
  int atStart = 1;
  if (!m) {
    return -1;
  }
  while (fgets(line, sizeof line, m)) {
    // (a line longer than this buffer comes in pieces: only its first piece holds the place)
    if (atStart) {
      const char* place = strchr(line, ' ');
      if (place) {
        place++;
        if (strcspn(place, " \n") == want && !strncmp(place, aDir, want)) {
          n++;
        }
      }
    }
    atStart = strchr(line, '\n') != NULL;
  }
  fclose(m);
  return n;
}

// 0: this process is not the private cards' (nothing is done). 1: it is, and the player's folders are in
// memory. A marked process that cannot have them so does not come back from here.
int
jihad_plugin_private(int aArgc, char** aArgv)
{
  const char* dirs[JIHAD_PRIVATE_MAX_DIRS];
  char* named = NULL;
  int ndirs = 0;
  int marked = 0;
  int i, n;
  // who this process was started as: inside a user namespace of its own it reads as root
  const uid_t uid = geteuid();
  const gid_t gid = getegid();

  for (i = 1; i < aArgc; i++) {
    if (aArgv[i] && !strcmp(aArgv[i], JIHAD_PRIVATE_MARK)) {
      marked = 1;
    }
  }
  if (!marked) {
    return 0;
  }

  // The folders: the player's two. A user's process alone (the proof) may be told others.
  {
    const char* e = uid != 0 ? getenv("JIHAD_PLUGIN_PRIVATE_DIRS") : NULL;
    if (e && *e) {
      char* save = NULL;
      char* p;
      named = strdup(e);
      if (!named) {
        jihad_private_refuse("the folders' list", NULL, ENOMEM);
      }
      for (p = strtok_r(named, ":", &save); p; p = strtok_r(NULL, ":", &save)) {
        if (ndirs == JIHAD_PRIVATE_MAX_DIRS) {
          jihad_private_refuse("the folders' list", "$JIHAD_PLUGIN_PRIVATE_DIRS", E2BIG);
        }
        if (p[0] != '/') {
          jihad_private_refuse("the folders' list", p, EINVAL);
        }
        dirs[ndirs++] = p;
      }
      if (!ndirs) {
        jihad_private_refuse("the folders' list", "$JIHAD_PLUGIN_PRIVATE_DIRS", EINVAL);
      }
    } else {
      for (i = 0; i < (int)(sizeof(kJihadPlayerDirs) / sizeof(kJihadPlayerDirs[0])); i++) {
        dirs[ndirs++] = kJihadPlayerDirs[i];
      }
    }
  }

  // One thread, or none of this holds: a namespace is left by the thread that asks, and a second thread
  // would stay where the folders are the real ones.
  n = jihad_private_entries("/proc/self/task");
  if (n < 0) {
    jihad_private_refuse("counting the threads", "/proc/self/task", errno);
  }
  if (n != 1) {
    char said[32];
    snprintf(said, sizeof said, "%d threads", n);
    jihad_private_refuse("one thread only", said, EBUSY);
  }

  if (uid != 0) {
    char map[64];
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
      jihad_private_refuse("unshare(CLONE_NEWUSER|CLONE_NEWNS)", NULL, errno);
    }
    // (a kernel older than 3.19 has no such file, and asks for none)
    if (jihad_private_write("/proc/self/setgroups", "deny") != 0 && errno != ENOENT) {
      jihad_private_refuse("writing", "/proc/self/setgroups", errno);
    }
    snprintf(map, sizeof map, "0 %u 1", (unsigned)uid);
    if (jihad_private_write("/proc/self/uid_map", map) != 0) {
      jihad_private_refuse("writing", "/proc/self/uid_map", errno);
    }
    snprintf(map, sizeof map, "0 %u 1", (unsigned)gid);
    if (jihad_private_write("/proc/self/gid_map", map) != 0) {
      jihad_private_refuse("writing", "/proc/self/gid_map", errno);
    }
  } else if (unshare(CLONE_NEWNS) != 0) {
    jihad_private_refuse("unshare(CLONE_NEWNS)", NULL, errno);
  }

  // Every mount this process sees becomes its own: without this a mount made below could be handed on to
  // the namespace it came from, where the mounts are shared.
  if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
    jihad_private_refuse("mount(/, MS_REC|MS_PRIVATE)", NULL, errno);
  }

  // Its copy of the storage's mount, let go. No mount there (a PC) is nothing to do; one that stays is a
  // refusal, because the device could then not hand its storage to a PC while a private movie lives.
  for (i = 0; ; i++) {
    n = jihad_private_mounted(kJihadStorage);
    if (n < 0) {
      jihad_private_refuse("reading", "/proc/self/mounts", errno);
    }
    if (n == 0) {
      break;
    }
    if (i == 8) {
      jihad_private_refuse("umount2(MNT_DETACH), still mounted:", kJihadStorage, EBUSY);
    }
    if (umount2(kJihadStorage, MNT_DETACH) != 0) {
      jihad_private_refuse("umount2(MNT_DETACH)", kJihadStorage, errno);
    }
  }

  for (i = 0; i < ndirs; i++) {
    struct stat st;
    struct statfs fs;
    // the folder itself, not what a link there points at
    if (lstat(dirs[i], &st) != 0) {
      jihad_private_refuse("the folder", dirs[i], errno);
    }
    if (!S_ISDIR(st.st_mode)) {
      jihad_private_refuse("the folder", dirs[i], ENOTDIR);
    }
    // No MS_NOEXEC: the real folders are on a file system that lets a file be mapped for running, and the
    // player keeps Adobe's signed runtime libraries under .adobe (JihadFlashRslTime.c, patch 0139). A module
    // the player could not map here would fail in a private card alone, and a private card's movie must work
    // as an ordinary card's does.
    if (mount("jihad-private", dirs[i], "tmpfs", MS_NOSUID | MS_NODEV, JIHAD_PRIVATE_TMPFS) != 0) {
      jihad_private_refuse("mount(tmpfs) over", dirs[i], errno);
    }
    // and what is there now, looked at: a file system in memory, with nothing in it
    if (statfs(dirs[i], &fs) != 0) {
      jihad_private_refuse("statfs", dirs[i], errno);
    }
    if ((unsigned long)fs.f_type != JIHAD_TMPFS_MAGIC) {
      jihad_private_refuse("not a file system in memory:", dirs[i], EXDEV);
    }
    n = jihad_private_entries(dirs[i]);
    if (n < 0) {
      jihad_private_refuse("reading", dirs[i], errno);
    }
    if (n != 0) {
      jihad_private_refuse("not empty:", dirs[i], ENOTEMPTY);
    }
  }

  // This player's frames go the engine's ordinary way, each answered before the next (the switch of
  // dom/plugins/ipc/PluginInstanceChild.cpp, read at the first frame). The daemon's lane off its main thread
  // (PluginInstanceParent.cpp, T-584) pairs a frame's note with its message by the instance's actor id, and
  // two player processes count their ids from the same start: with this player's frames never noted there,
  // the ordinary cards' movies are paired exactly as before.
  if (setenv("JIHAD_PLUGIN_SYNC_SHOW", "1", 1) != 0) {
    jihad_private_refuse("setenv", "JIHAD_PLUGIN_SYNC_SHOW", errno);
  }

  fprintf(stderr, "[jihad-npapi-child] private: the player's folders are in memory (%d folders)\n", ndirs);
  fflush(stderr);
  free(named);
  return 1;
}
