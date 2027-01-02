/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Implementation of nsIFile for "unixy" systems.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "mozilla/CheckedInt.h"
#include "mozilla/DebugOnly.h"
#include "mozilla/FilePreferences.h"
#include "mozilla/Sprintf.h"
#include "mozilla/dom/Promise.h"
#include "nsLocalFile.h"
#include "prtime.h"

#if defined(XP_MACOSX)
#  include <sys/xattr.h>
#endif

#if defined(USE_LINUX_QUOTACTL)
#  include <sys/mount.h>
#  include <sys/quota.h>
#  include <sys/sysmacros.h>
#  ifndef BLOCK_SIZE
#    define BLOCK_SIZE 1024 /* kernel block size */
#  endif
#endif

#include "nsCOMPtr.h"
#include "nsDirectoryServiceDefs.h"
#include "nsIDirectoryEnumerator.h"
#include "nsIFile.h"
#include "nsSimpleEnumerator.h"
#include "nsString.h"
#include "nsSystemInfo.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif
#include "private/pprio.h"
#include "prlink.h"

#ifdef MOZ_WIDGET_GTK
#  include "nsIGIOService.h"
#  ifdef MOZ_ENABLE_DBUS
#    include "mozilla/WidgetUtilsGtk.h"
#    include "mozilla/widget/AsyncDBus.h"
#  endif
#endif

#ifdef MOZ_WIDGET_COCOA
#  include <Carbon/Carbon.h>

#  include "CocoaFileUtils.h"

static nsresult MacErrorMapper(OSErr inErr);
#endif

#ifdef MOZ_WIDGET_ANDROID
#  include <linux/magic.h>

#  include "mozilla/java/GeckoAppShellWrappers.h"
#  include "nsIMIMEService.h"
#endif

#include "nsNativeCharsetUtils.h"
#include "nsTraceRefcnt.h"
#include "nsXULAppAPI.h"

/**
 *  we need these for statfs()
 */
#ifdef HAVE_SYS_STATVFS_H
#  if defined(__osf__) && defined(__DECCXX)
extern "C" int statvfs(const char*, struct statvfs*);
#  endif
#  include <sys/statvfs.h>
#endif

#ifdef HAVE_SYS_STATFS_H
#  include <sys/statfs.h>
#endif

#ifdef HAVE_SYS_VFS_H
#  include <sys/vfs.h>
#endif

#if defined(HAVE_STATVFS64) && (!defined(LINUX) && !defined(__osf__))
#  define STATFS statvfs64
#  define F_BSIZE f_frsize
#elif defined(HAVE_STATVFS) && (!defined(LINUX) && !defined(__osf__))
#  define STATFS statvfs
#  define F_BSIZE f_frsize
#elif defined(HAVE_STATFS64)
#  define STATFS statfs64
#  define F_BSIZE f_bsize
#elif defined(HAVE_STATFS)
#  define STATFS statfs
#  define F_BSIZE f_bsize
#endif

// Check for fast file copy functions:
//
#if defined(XP_DARWIN)
// For macOS and iOS, use copyfile:
// https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/copyfile.3.html
#  include <copyfile.h>
#elif defined(XP_LINUX)
// Fox Linux, use sendfile.
// It's faster than the previous naive implementation we had because it avoids
// memory copies between the kernel and the userspace.
// Note copy_file_range could be used instead, but requires glibc >= 2.27 (our
// minimal requirement is glibc 2.17 currently). It provides similar performance
// to sendfile on ext4 filesystems, but should provide better performance on
// filesystems with reflink (Btrfs, XFS).
#  include <sys/sendfile.h>
#endif

using namespace mozilla;

#define CHECK_mPath()                                     \
  do {                                                    \
    if (mPath.IsEmpty()) return NS_ERROR_NOT_INITIALIZED; \
    if (!FilePreferences::IsAllowedPath(mPath))           \
      return NS_ERROR_FILE_ACCESS_DENIED;                 \
  } while (0)

#if defined(MOZ_ENABLE_DBUS) && defined(MOZ_WIDGET_GTK)
// Prefix for files exported through document portal when we are
// in a sandboxed environment (Flatpak).
static const nsCString& GetDocumentStorePath() {
  static const nsDependentCString sDocumentStorePath = [] {
    nsCString storePath = nsPrintfCString("/run/user/%d/doc/", getuid());
    // Intentionally put into a ToNewCString copy, rather than just making a
    // static nsCString to avoid leakchecking errors, since we really want to
    // leak this string.
    return nsDependentCString(ToNewCString(storePath), storePath.Length());
  }();
  return sDocumentStorePath;
}
#endif

static PRTime TimespecToMillis(const struct timespec& aTimeSpec) {
  return PRTime(aTimeSpec.tv_sec) * PR_MSEC_PER_SEC +
         PRTime(aTimeSpec.tv_nsec) / PR_NSEC_PER_MSEC;
}

/* directory enumerator */
class nsDirEnumeratorUnix final : public nsSimpleEnumerator,
                                  public nsIDirectoryEnumerator {
 public:
  static nsresult Create(nsLocalFile* aParent,
                         RefPtr<nsDirEnumeratorUnix>& aResult);

  // nsISupports interface
  NS_DECL_ISUPPORTS_INHERITED

  // nsISimpleEnumerator interface
  NS_DECL_NSISIMPLEENUMERATOR

  // nsIDirectoryEnumerator interface
  NS_DECL_NSIDIRECTORYENUMERATOR

  NS_FORWARD_NSISIMPLEENUMERATORBASE(nsSimpleEnumerator::)

  const nsID& DefaultInterface() override { return NS_GET_IID(nsIFile); }

 private:
  nsDirEnumeratorUnix() : mDir(nullptr), mEntry(nullptr) {}
  ~nsDirEnumeratorUnix() override;

  NS_IMETHOD GetNextEntry();

  DIR* mDir;
  struct dirent* mEntry;
  nsCString mParentPath;
};

nsDirEnumeratorUnix::~nsDirEnumeratorUnix() { Close(); }

NS_IMPL_ISUPPORTS_INHERITED(nsDirEnumeratorUnix, nsSimpleEnumerator,
                            nsIDirectoryEnumerator)

nsresult nsDirEnumeratorUnix::Create(nsLocalFile* aParent,
                                     RefPtr<nsDirEnumeratorUnix>& aResult) {
  RefPtr<nsDirEnumeratorUnix> self = new nsDirEnumeratorUnix();

  if (NS_FAILED(aParent->GetNativePath(self->mParentPath)) ||
      self->mParentPath.IsEmpty()) {
    return NS_ERROR_FILE_INVALID_PATH;
  }

  // When enumerating the directory, the paths must have a slash at the end.
  nsAutoCString dirPathWithSlash(self->mParentPath);
  dirPathWithSlash.Append('/');
  if (!FilePreferences::IsAllowedPath(dirPathWithSlash)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

  self->mDir = opendir(self->mParentPath.get());
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_opendir_null(self->mDir ? 1 : 0)) {
#else
  if (!self->mDir) {
#endif
    return NSRESULT_FOR_ERRNO();
  }

  nsresult rv = self->GetNextEntry();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_dir_create_rv_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  aResult = std::move(self);
  return NS_OK;
}

NS_IMETHODIMP
nsDirEnumeratorUnix::HasMoreElements(bool* aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  *aResult =
      fb_xpcom_lfu_enum_has_more(mDir ? 1 : 0, mEntry ? 1 : 0) != 0;
#else
  *aResult = mDir && mEntry;
#endif
  if (!*aResult) {
    Close();
  }
  return NS_OK;
}

NS_IMETHODIMP
nsDirEnumeratorUnix::GetNext(nsISupports** aResult) {
  nsCOMPtr<nsIFile> file;
  nsresult rv = GetNextFile(getter_AddRefs(file));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_enum_next_rv_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_create_no_file(file ? 1 : 0)) {
#else
  if (!file) {
#endif
    return NS_ERROR_FAILURE;
  }
  file.forget(aResult);
  return NS_OK;
}

NS_IMETHODIMP
nsDirEnumeratorUnix::GetNextEntry() {
  do {
    errno = 0;
    mEntry = readdir(mDir);

    // end of dir or error
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_readdir_end(mEntry ? 1 : 0)) {
#else
    if (!mEntry) {
#endif
      return NSRESULT_FOR_ERRNO();
    }

    // keep going past "." and ".."
#ifdef MOZ_FIREBLOOD_GECKO
  } while (fb_xpcom_lfu_is_dot_or_dotdot(
               static_cast<uint8_t>(mEntry->d_name[0]),
               static_cast<uint8_t>(mEntry->d_name[1]),
               mEntry->d_name[1] == '\0'
                   ? 0
                   : static_cast<uint8_t>(mEntry->d_name[2])) != 0);
#else
  } while (mEntry->d_name[0] == '.' &&
           (mEntry->d_name[1] == '\0' ||  // .\0
            (mEntry->d_name[1] == '.' && mEntry->d_name[2] == '\0')));  // ..\0
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsDirEnumeratorUnix::GetNextFile(nsIFile** aResult) {
  nsresult rv;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_enum_missing_state(mDir ? 1 : 0, mEntry ? 1 : 0) != 0) {
#else
  if (!mDir || !mEntry) {
#endif
    *aResult = nullptr;
    return NS_OK;
  }

  nsCOMPtr<nsIFile> file = new nsLocalFile();

  rv = file->InitWithNativePath(mParentPath);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_enum_next_file_failed(static_cast<uint32_t>(rv)) != 0 ||
      NS_FAILED(rv = file->AppendNative(nsDependentCString(mEntry->d_name)))) {
    return rv;
  }
#else
  if (NS_FAILED(rv) ||
      NS_FAILED(rv = file->AppendNative(nsDependentCString(mEntry->d_name)))) {
    return rv;
  }
#endif

  file.forget(aResult);
  return GetNextEntry();
}

NS_IMETHODIMP
nsDirEnumeratorUnix::Close() {
  if (mDir) {
    closedir(mDir);
    mDir = nullptr;
  }
  return NS_OK;
}

nsLocalFile::nsLocalFile() = default;

nsLocalFile::nsLocalFile(const nsLocalFile& aOther) : mPath(aOther.mPath) {}

#ifdef MOZ_WIDGET_COCOA
NS_IMPL_ISUPPORTS(nsLocalFile, nsILocalFileMac, nsIFile)
#else
NS_IMPL_ISUPPORTS(nsLocalFile, nsIFile)
#endif

nsresult nsLocalFile::nsLocalFileConstructor(const nsIID& aIID,
                                             void** aInstancePtr) {
  if (NS_WARN_IF(!aInstancePtr)) {
    return NS_ERROR_INVALID_ARG;
  }

  *aInstancePtr = nullptr;

  nsCOMPtr<nsIFile> inst = new nsLocalFile();
  return inst->QueryInterface(aIID, aInstancePtr);
}

nsresult nsLocalFile::StatFile(struct STAT* statInfo) {
  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_stat_call_failed(STAT(mPath.get(), statInfo)) != 0) {
    // try lstat it may be a symlink
    if (fb_xpcom_lfu_stat_call_failed(LSTAT(mPath.get(), statInfo)) != 0) {
      return NSRESULT_FOR_ERRNO();
    }
  }
#else
  if (STAT(mPath.get(), statInfo) == -1) {
    // try lstat it may be a symlink
    if (LSTAT(mPath.get(), statInfo) == -1) {
      return NSRESULT_FOR_ERRNO();
    }
  }
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::Clone(nsIFile** aFile) {
  // Just copy-construct ourselves
  RefPtr<nsLocalFile> copy = new nsLocalFile(*this);
  copy.forget(aFile);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::InitWithNativePath(const nsACString& aFilePath) {
  if (aFilePath.IsEmpty()) {
    return NS_ERROR_FILE_UNRECOGNIZED_PATH;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_is_tilde_char(static_cast<uint8_t>(aFilePath.First())) !=
      0) {
    if (fb_xpcom_lfu_is_home_prefix(
            static_cast<uint64_t>(aFilePath.Length()),
            aFilePath.Length() > 1
                ? static_cast<uint8_t>(aFilePath.CharAt(1))
                : 0) != 0) {
#else
  if (aFilePath.First() == '~') {
    if (aFilePath.Length() == 1 || aFilePath.CharAt(1) == '/') {
#endif
      // Home dir for the current user

      nsCOMPtr<nsIFile> homeDir;
      nsAutoCString homePath;
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu_init_home_rv_failed(static_cast<uint32_t>(
              NS_GetSpecialDirectory(NS_OS_HOME_DIR,
                                     getter_AddRefs(homeDir)))) != 0 ||
          NS_FAILED(homeDir->GetNativePath(homePath))) {
        return NS_ERROR_FAILURE;
      }
#else
      if (NS_FAILED(NS_GetSpecialDirectory(NS_OS_HOME_DIR,
                                           getter_AddRefs(homeDir))) ||
          NS_FAILED(homeDir->GetNativePath(homePath))) {
        return NS_ERROR_FAILURE;
      }
#endif

      mPath = std::move(homePath);
      if (aFilePath.Length() > 2) {
        mPath.Append(Substring(aFilePath, 1));
      }
    } else {
      // Home dir for an arbitrary user e.g. `~user/dir` -> `<home>/user/dir`
      // (`/Users/foo/bar` on Mac). The accurate way to get this directory
      // is with `getpwnam`, but we would like to avoid doing blocking
      // filesystem I/O while creating an `nsIFile`.

      mPath =
#ifdef XP_MACOSX
          "/Users/"_ns
#else
          "/home/"_ns
#endif
          + Substring(aFilePath, 1);
    }
  } else {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_is_not_slash_char(
            static_cast<uint8_t>(aFilePath.First())) != 0) {
      return NS_ERROR_FILE_UNRECOGNIZED_PATH;
    }
#else
    if (aFilePath.First() != '/') {
      return NS_ERROR_FILE_UNRECOGNIZED_PATH;
    }
#endif
    mPath = aFilePath;
  }

  if (!FilePreferences::IsAllowedPath(mPath)) {
    mPath.Truncate();
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

  // trim off trailing slashes
  ssize_t len = mPath.Length();
#ifdef MOZ_FIREBLOOD_GECKO
  while (fb_xpcom_lfu_is_trim_slash(
             static_cast<int64_t>(len),
             len > 0 ? static_cast<uint8_t>(mPath[len - 1]) : 0) != 0) {
    --len;
  }
#else
  while ((len > 1) && (mPath[len - 1] == '/')) {
    --len;
  }
#endif
  mPath.SetLength(len);

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::CreateAllAncestors(uint32_t aPermissions) {
  CHECK_mPath();

  // <jband> I promise to play nice
  char* buffer = mPath.BeginWriting();
  char* slashp = buffer;
  int mkdir_result = 0;
  int mkdir_errno;

#ifdef DEBUG_NSIFILE
  fprintf(stderr, "nsIFile: before: %s\n", buffer);
#endif

  while ((slashp = strchr(slashp + 1, '/'))) {
    /*
     * Sequences of '/' are equivalent to a single '/'.
     */
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_is_slash_char(static_cast<uint8_t>(slashp[1])) != 0) {
      continue;
    }
#else
    if (slashp[1] == '/') {
      continue;
    }
#endif

    /*
     * If the path has a trailing slash, don't make the last component,
     * because we'll get EEXIST in Create when we try to build the final
     * component again, and it's easier to condition the logic here than
     * there.
     */
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_is_nul_char(static_cast<uint8_t>(slashp[1])) != 0) {
      break;
    }
#else
    if (slashp[1] == '\0') {
      break;
    }
#endif

    /* Temporarily NULL-terminate here */
    *slashp = '\0';
#ifdef DEBUG_NSIFILE
    fprintf(stderr, "nsIFile: mkdir(\"%s\")\n", buffer);
#endif
    mkdir_result = mkdir(buffer, aPermissions);
    if (mkdir_result == -1) {
      mkdir_errno = errno;
      /*
       * Always set |errno| to EEXIST if the dir already exists
       * (we have to do this here since the errno value is not consistent
       * in all cases - various reasons like different platform,
       * automounter-controlled dir, etc. can affect it (see bug 125489
       * for details)).
       */
      if (mkdir_errno != EEXIST && access(buffer, F_OK) == 0) {
        mkdir_errno = EEXIST;
      }
#ifdef DEBUG_NSIFILE
      fprintf(stderr, "nsIFile: errno: %d\n", mkdir_errno);
#endif
    }

    /* Put the / back */
    *slashp = '/';
  }

  /*
   * We could get EEXIST for an existing file -- not directory --
   * but that's OK: we'll get ENOTDIR when we try to make the final
   * component of the path back in Create and error out appropriately.
   */
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_mkdir_failed(mkdir_result, mkdir_errno, EEXIST) != 0) {
    return NS_ERROR_FAILURE;
  }
#else
  if (mkdir_result == -1 && mkdir_errno != EEXIST) {
    return NS_ERROR_FAILURE;
  }
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::OpenNSPRFileDesc(int32_t aFlags, int32_t aMode,
                              PRFileDesc** aResult) {
  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }
  *aResult = PR_Open(mPath.get(), aFlags, aMode);
  if (!*aResult) {
    return NS_ErrorAccordingToNSPR();
  }

  if (aFlags & DELETE_ON_CLOSE) {
    PR_Delete(mPath.get());
  }

#if defined(HAVE_POSIX_FADVISE)
  if (aFlags & OS_READAHEAD) {
    posix_fadvise(PR_FileDesc2NativeHandle(*aResult), 0, 0,
                  POSIX_FADV_SEQUENTIAL);
  }
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::OpenANSIFileDesc(const char* aMode, FILE** aResult) {
  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }
  *aResult = fopen(mPath.get(), aMode);
  if (!*aResult) {
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

static int do_create(const char* aPath, int aFlags, mode_t aMode,
                     PRFileDesc** aResult) {
  *aResult = PR_Open(aPath, aFlags, aMode);
  return *aResult ? 0 : -1;
}

static int do_mkdir(const char* aPath, int aFlags, mode_t aMode,
                    PRFileDesc** aResult) {
  *aResult = nullptr;
  return mkdir(aPath, aMode);
}

nsresult nsLocalFile::CreateAndKeepOpen(uint32_t aType, int aFlags,
                                        uint32_t aPermissions,
                                        bool aSkipAncestors,
                                        PRFileDesc** aResult) {
  CHECK_mPath();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_is_valid_create_type(aType, NORMAL_FILE_TYPE,
                                        DIRECTORY_TYPE) == 0) {
    return NS_ERROR_FILE_UNKNOWN_TYPE;
  }
#else
  if (aType != NORMAL_FILE_TYPE && aType != DIRECTORY_TYPE) {
    return NS_ERROR_FILE_UNKNOWN_TYPE;
  }
#endif

  int (*createFunc)(const char*, int, mode_t, PRFileDesc**) =
      (aType == NORMAL_FILE_TYPE) ? do_create : do_mkdir;

  int result = createFunc(mPath.get(), aFlags, aPermissions, aResult);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_create_needs_ancestors(result, errno, ENOENT,
                                          aSkipAncestors ? 1 : 0) != 0) {
    int dirperm = static_cast<int>(fb_xpcom_lfu_perm_to_dirperm(aPermissions));
#else
  if (result == -1 && errno == ENOENT && !aSkipAncestors) {
    /*
     * If we failed because of missing ancestor components, try to create
     * them and then retry the original creation.
     *
     * Ancestor directories get the same permissions as the file we're
     * creating, with the X bit set for each of (user,group,other) with
     * an R bit in the original permissions.    If you want to do anything
     * fancy like setgid or sticky bits, do it by hand.
     */
    int dirperm = aPermissions;
    if (aPermissions & S_IRUSR) {
      dirperm |= S_IXUSR;
    }
    if (aPermissions & S_IRGRP) {
      dirperm |= S_IXGRP;
    }
    if (aPermissions & S_IROTH) {
      dirperm |= S_IXOTH;
    }
#endif

#ifdef DEBUG_NSIFILE
    fprintf(stderr, "nsIFile: perm = %o, dirperm = %o\n", aPermissions,
            dirperm);
#endif

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_create_anc_rv_failed(
            static_cast<uint32_t>(CreateAllAncestors(dirperm))) != 0) {
      return NS_ERROR_FAILURE;
    }
#else
    if (NS_FAILED(CreateAllAncestors(dirperm))) {
      return NS_ERROR_FAILURE;
    }
#endif

#ifdef DEBUG_NSIFILE
    fprintf(stderr, "nsIFile: Create(\"%s\") again\n", mPath.get());
#endif
    result = createFunc(mPath.get(), aFlags, aPermissions, aResult);
  }
  return NSRESULT_FOR_RETURN(result);
}

NS_IMETHODIMP
nsLocalFile::Create(uint32_t aType, uint32_t aPermissions,
                    bool aSkipAncestors) {
  CHECK_mPath();

  PRFileDesc* junk = nullptr;
  nsresult rv = CreateAndKeepOpen(
      aType, PR_WRONLY | PR_CREATE_FILE | PR_TRUNCATE | PR_EXCL, aPermissions,
      aSkipAncestors, &junk);
  if (junk) {
    PR_Close(junk);
  }
  return rv;
}

NS_IMETHODIMP
nsLocalFile::AppendNative(const nsACString& aFragment) {
  if (aFragment.IsEmpty()) {
    return NS_OK;
  }

  // only one component of path can be appended and cannot append ".."
  nsACString::const_iterator begin, end;
  if (aFragment.EqualsASCII("..") ||
      FindCharInReadable('/', aFragment.BeginReading(begin),
                         aFragment.EndReading(end))) {
    return NS_ERROR_FILE_UNRECOGNIZED_PATH;
  }

  return AppendRelativeNativePath(aFragment);
}

NS_IMETHODIMP
nsLocalFile::AppendRelativeNativePath(const nsACString& aFragment) {
  if (aFragment.IsEmpty()) {
    return NS_OK;
  }

  // No leading '/' and cannot be ".."
  if (aFragment.First() == '/' || aFragment.EqualsASCII("..")) {
    return NS_ERROR_FILE_UNRECOGNIZED_PATH;
  }

  if (aFragment.Contains('/')) {
    // can't contain .. as a path component. Ensure that the valid components
    // "foo..foo", "..foo", and "foo.." are not falsely detected,
    // but the invalid paths "../", "foo/..", "foo/../foo",
    // "../foo", etc are.
    constexpr auto doubleDot = "/.."_ns;
    nsACString::const_iterator start, end, offset;
    aFragment.BeginReading(start);
    aFragment.EndReading(end);
    offset = end;
    while (FindInReadable(doubleDot, start, offset)) {
      if (offset == end || *offset == '/') {
        return NS_ERROR_FILE_UNRECOGNIZED_PATH;
      }
      start = offset;
      offset = end;
    }

    // catches the remaining cases of prefixes
    if (StringBeginsWith(aFragment, "../"_ns)) {
      return NS_ERROR_FILE_UNRECOGNIZED_PATH;
    }
  }

  if (!mPath.EqualsLiteral("/")) {
    mPath.Append('/');
  }
  mPath.Append(aFragment);

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::Normalize() {
  char resolved_path[PATH_MAX] = "";
  char* resolved_path_ptr = nullptr;

  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

  resolved_path_ptr = realpath(mPath.get(), resolved_path);

  // if there is an error, the return is null.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_realpath_null(resolved_path_ptr ? 1 : 0)) {
#else
  if (!resolved_path_ptr) {
#endif
    return NSRESULT_FOR_ERRNO();
  }

  mPath = resolved_path;
  return NS_OK;
}

void nsLocalFile::LocateNativeLeafName(nsACString::const_iterator& aBegin,
                                       nsACString::const_iterator& aEnd) {
  mPath.BeginReading(aBegin);
  mPath.EndReading(aEnd);

  nsACString::const_iterator it = aEnd;
  nsACString::const_iterator stop = aBegin;
  --stop;
  while (--it != stop) {
    if (*it == '/') {
      aBegin = ++it;
      return;
    }
  }

  MOZ_ASSERT_UNREACHABLE("nsLocalFile path should be absolute but is not!");
}

NS_IMETHODIMP
nsLocalFile::GetNativeLeafName(nsACString& aLeafName) {
  nsACString::const_iterator begin, end;
  LocateNativeLeafName(begin, end);
  aLeafName = Substring(begin, end);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::SetNativeLeafName(const nsACString& aLeafName) {
  nsACString::const_iterator begin, end;
  LocateNativeLeafName(begin, end);
  mPath.Replace(begin.get() - mPath.get(), Distance(begin, end), aLeafName);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetDisplayName(nsAString& aLeafName) {
  return GetLeafName(aLeafName);
}

NS_IMETHODIMP
nsLocalFile::HostPath(JSContext* aCx, dom::Promise** aPromise) {
  MOZ_ASSERT(aCx);
  MOZ_ASSERT(aPromise);

  nsIGlobalObject* globalObject = xpc::CurrentNativeGlobal(aCx);
  if (NS_WARN_IF(!globalObject)) {
    return NS_ERROR_FAILURE;
  }

  ErrorResult result;
  RefPtr<dom::Promise> retPromise = dom::Promise::Create(globalObject, result);
  if (NS_WARN_IF(result.Failed())) {
    return result.StealNSResult();
  }

#if defined(MOZ_ENABLE_DBUS) && defined(MOZ_WIDGET_GTK)
  if (!widget::IsRunningUnderFlatpak() ||
      !StringBeginsWith(mPath, GetDocumentStorePath())) {
    retPromise->MaybeResolve(mPath);
    retPromise.forget(aPromise);
    return NS_OK;
  }

  nsCString docId = [this] {
    auto subPath = Substring(mPath, GetDocumentStorePath().Length());
    if (auto idx = subPath.Find("/"); idx > 0) {
      subPath.Truncate(idx);
    }
    return nsCString(subPath);
  }();

  const char kServiceName[] = "org.freedesktop.portal.Documents";
  const char kDBusPath[] = "/org/freedesktop/portal/documents";
  const char kInterfaceName[] = "org.freedesktop.portal.Documents";

  widget::CreateDBusProxyForBus(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE,
                                /* aInterfaceInfo = */ nullptr, kServiceName,
                                kDBusPath, kInterfaceName)
      ->Then(
          GetCurrentSerialEventTarget(), __func__,
          [this, self = RefPtr(this), docId = std::move(docId),
           retPromise](RefPtr<GDBusProxy>&& aProxy) {
            RefPtr<GVariant> version = dont_AddRef(
                g_dbus_proxy_get_cached_property(aProxy, "version"));
            if (!version ||
                !g_variant_is_of_type(version, G_VARIANT_TYPE_UINT32)) {
              g_printerr(
                  "nsIFile: failed to get host path for %s: Invalid value.\n",
                  mPath.get());
              retPromise->MaybeReject(NS_ERROR_FAILURE);
              return;
            }

            if (g_variant_get_uint32(version) < 5) {
              g_printerr(
                  "nsIFile: failed to get host path for %s: Document "
                  "portal in version 5 is required.\n",
                  mPath.get());
              retPromise->MaybeReject(NS_ERROR_NOT_AVAILABLE);
              return;
            }

            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("(as)"));
            g_variant_builder_open(&builder, G_VARIANT_TYPE("as"));
            g_variant_builder_add(&builder, "s", docId.get());
            g_variant_builder_close(&builder);

            RefPtr<GVariant> args = dont_AddRef(
                g_variant_ref_sink(g_variant_builder_end(&builder)));

#ifdef MOZ_FIREBLOOD_GECKO
            if (fb_xpcom_lfu3_args_null(args ? 1 : 0)) {
#else
            if (!args) {
#endif
              g_printerr(
                  "nsIFile: failed to get host path for %s: "
                  "Invalid value.\n",
                  mPath.get());
              retPromise->MaybeReject(NS_ERROR_FAILURE);
              return;
            }

            widget::DBusProxyCall(aProxy, "GetHostPaths", args,
                                  G_DBUS_CALL_FLAGS_NONE, -1,
                                  /* cancellable */ nullptr)
                ->Then(
                    GetCurrentSerialEventTarget(), __func__,
                    [this, self = RefPtr(this), docId,
                     retPromise](RefPtr<GVariant>&& aResult) {
                      RefPtr<GVariant> result = dont_AddRef(
                          g_variant_get_child_value(aResult.get(), 0));
                      if (!g_variant_is_of_type(result,
                                                G_VARIANT_TYPE("a{say}"))) {
                        g_printerr(
                            "nsIFile: failed to get host path for %s: "
                            "Invalid value.\n",
                            mPath.get());
                        retPromise->MaybeReject(NS_ERROR_FAILURE);
                        return;
                      }

                      const gchar* key = nullptr;
                      const gchar* path = nullptr;
                      GVariantIter* iter = g_variant_iter_new(result);

                      while (
                          g_variant_iter_loop(iter, "{&s^&ay}", &key, &path)) {
                        if (g_strcmp0(key, docId.get()) == 0) {
                          retPromise->MaybeResolve(nsDependentCString(path));
                          g_variant_iter_free(iter);
                          return;
                        }
                      }

                      g_variant_iter_free(iter);
                      g_printerr(
                          "nsIFile: failed to get host path for %s: "
                          "Invalid value.\n",
                          mPath.get());
                      retPromise->MaybeReject(NS_ERROR_FAILURE);
                    },
                    [this, self = RefPtr(this),
                     retPromise](GUniquePtr<GError>&& aError) {
                      g_printerr(
                          "nsIFile: failed to get host path for %s: %s.\n",
                          mPath.get(), aError->message);
                      retPromise->MaybeReject(NS_ERROR_FAILURE);
                    });
          },
          [this, self = RefPtr(this), retPromise](GUniquePtr<GError>&& aError) {
            g_printerr("nsIFile: failed to get host path for %s: %s.\n",
                       mPath.get(), aError->message);
            retPromise->MaybeReject(NS_ERROR_NOT_AVAILABLE);
          });
#else
  retPromise->MaybeResolve(mPath);
#endif
  retPromise.forget(aPromise);
  return NS_OK;
}

nsCString nsLocalFile::NativePath() { return mPath; }

nsresult nsIFile::GetNativePath(nsACString& aResult) {
  aResult = NativePath();
  return NS_OK;
}

nsCString nsIFile::HumanReadablePath() {
  nsCString path;
  DebugOnly<nsresult> rv = GetNativePath(path);
  MOZ_ASSERT(NS_SUCCEEDED(rv));
  return path;
}

nsresult nsLocalFile::GetNativeTargetPathName(nsIFile* aNewParent,
                                              const nsACString& aNewName,
                                              nsACString& aResult) {
  nsresult rv;
  nsCOMPtr<nsIFile> oldParent;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_no_new_parent(aNewParent ? 1 : 0)) {
#else
  if (!aNewParent) {
#endif
    rv = GetParent(getter_AddRefs(oldParent));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_target_parent_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
    aNewParent = oldParent.get();
  } else {
    // check to see if our target directory exists
    bool targetExists;
    rv = aNewParent->Exists(&targetExists);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_target_exists_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_target_missing(targetExists ? 1 : 0)) {
#else
    if (!targetExists) {
#endif
      rv = aNewParent->Create(DIRECTORY_TYPE, 0755);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu_target_create_failed(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
#else
      if (NS_FAILED(rv)) {
        return rv;
      }
#endif
    } else {
      // make sure that the target is actually a directory
      bool targetIsDirectory;
      rv = aNewParent->IsDirectory(&targetIsDirectory);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu_target_isdir_failed(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
#else
      if (NS_FAILED(rv)) {
        return rv;
      }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu3_target_not_dir(targetIsDirectory ? 1 : 0)) {
#else
      if (!targetIsDirectory) {
#endif
        return NS_ERROR_FILE_DESTINATION_NOT_DIR;
      }
    }
  }

  nsACString::const_iterator nameBegin, nameEnd;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_name_nonempty(aNewName.IsEmpty() ? 1 : 0)) {
#else
  if (!aNewName.IsEmpty()) {
#endif
    aNewName.BeginReading(nameBegin);
    aNewName.EndReading(nameEnd);
  } else {
    LocateNativeLeafName(nameBegin, nameEnd);
  }

  nsAutoCString dirName;
  rv = aNewParent->GetNativePath(dirName);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_target_getpath_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  aResult = dirName + "/"_ns + Substring(nameBegin, nameEnd);
  return NS_OK;
}

nsresult nsLocalFile::CopyDirectoryTo(nsIFile* aNewParent) {
  nsresult rv;
  bool dirCheck;  // Used for various tests like Equals, Exists, isDir, etc.
  bool isSymlink;
  uint32_t oldPerms;

  rv = IsDirectory(&dirCheck);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copydir_isdir_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_copy_not_dir1(dirCheck ? 1 : 0)) {
#else
  if (!dirCheck) {
#endif
    return CopyToNative(aNewParent, ""_ns);
  }

  rv = Equals(aNewParent, &dirCheck);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copydir_equals_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
  if (dirCheck) {
    // can't copy dir to itself
    return NS_ERROR_INVALID_ARG;
  }

  rv = aNewParent->Exists(&dirCheck);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copydir_exists_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
  // get the dirs old permissions
  rv = GetPermissions(&oldPerms);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copydir_perms_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
  uint32_t createPerms = fb_xpcom_lfu_dir_create_perms(oldPerms);
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
  // Create the directory writable so its children can be copied into it, and
  // apply the source permissions, minus the umask like mkdir does, once they
  // have been copied.
  uint32_t createPerms = oldPerms | S_IRWXU;
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_copy_not_dir2(dirCheck ? 1 : 0)) {
#else
  if (!dirCheck) {
#endif
    rv = aNewParent->Create(DIRECTORY_TYPE, createPerms);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_create_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
  } else {  // dir exists lets try to use leaf
    nsAutoCString leafName;
    rv = GetNativeLeafName(leafName);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_leaf_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
    rv = aNewParent->AppendNative(leafName);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_append_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
    rv = aNewParent->Exists(&dirCheck);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_exists2_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
    if (dirCheck) {
      return NS_ERROR_FILE_ALREADY_EXISTS;  // dest exists
    }
    rv = aNewParent->Create(DIRECTORY_TYPE, createPerms);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_create2_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
  }

  nsCOMPtr<nsIDirectoryEnumerator> dirIterator;
  rv = GetDirectoryEntries(getter_AddRefs(dirIterator));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copydir_entries_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  nsCOMPtr<nsIFile> entry;
  while (NS_SUCCEEDED(dirIterator->GetNextFile(getter_AddRefs(entry))) &&
         entry) {
    rv = entry->IsSymlink(&isSymlink);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_ent_link_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
    rv = entry->IsDirectory(&dirCheck);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_cdir_ent_dir_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
    if (fb_xpcom_lfu2_cdir_is_real_dir(dirCheck ? 1 : 0, isSymlink ? 1 : 0) !=
        0) {
      nsCOMPtr<nsIFile> destClone;
      rv = aNewParent->Clone(getter_AddRefs(destClone));
      if (fb_xpcom_lfu2_cdir_clone_ok(static_cast<uint32_t>(rv)) != 0) {
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
    if (dirCheck && !isSymlink) {
      nsCOMPtr<nsIFile> destClone;
      rv = aNewParent->Clone(getter_AddRefs(destClone));
      if (NS_SUCCEEDED(rv)) {
#endif
        if (NS_FAILED(rv = entry->CopyToNative(destClone, ""_ns))) {
#ifdef DEBUG
          nsresult rv2;
          nsAutoCString pathName;
          if (NS_FAILED(rv2 = entry->GetNativePath(pathName))) {
            return rv2;
          }
          printf("Operation not supported: %s\n", pathName.get());
#endif
#ifdef MOZ_FIREBLOOD_GECKO
          if (fb_xpcom_lfu_is_create_oom(
                  static_cast<uint32_t>(rv),
                  static_cast<uint32_t>(NS_ERROR_OUT_OF_MEMORY)) != 0) {
            return rv;
          }
#else
          if (rv == NS_ERROR_OUT_OF_MEMORY) {
            return rv;
          }
#endif
          continue;
        }
      }
    } else {
      if (NS_FAILED(rv = entry->CopyToNative(aNewParent, ""_ns))) {
#ifdef DEBUG
        nsresult rv2;
        nsAutoCString pathName;
        if (NS_FAILED(rv2 = entry->GetNativePath(pathName))) {
          return rv2;
        }
        printf("Operation not supported: %s\n", pathName.get());
#endif
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_xpcom_lfu2_cdir_ent_oom(
                static_cast<uint32_t>(rv),
                static_cast<uint32_t>(NS_ERROR_OUT_OF_MEMORY)) != 0) {
          return rv;
        }
#else
        if (rv == NS_ERROR_OUT_OF_MEMORY) {
          return rv;
        }
#endif
        continue;
      }
    }
  }
  if (createPerms != oldPerms) {
#ifdef MOZ_FIREBLOOD_GECKO
    return aNewParent->SetPermissions(
        fb_xpcom_lfu_effective_umask_perms(oldPerms, nsSystemInfo::gUserUmask));
#else
    return aNewParent->SetPermissions(oldPerms & ~nsSystemInfo::gUserUmask);
#endif
  }
  return NS_OK;
}

namespace {
// A simple file copy function, to be used when no native fast functions are
// available, or if calling such functions failed.
nsresult CopyToFallback(PRFileDesc* oldFD, PRFileDesc* newFD) {
  char buf[BUFSIZ];
  int32_t bytesRead;
  // DONE: Does PR_Read() return bytesRead < 0 for error?
  // Yes., The errors from PR_Read are not so common and
  // the value may not have correspondence in NS_ERROR_*, but
  // we do catch it still, immediately after while() loop.
#ifdef MOZ_FIREBLOOD_GECKO
  while (fb_xpcom_lfu2_copy_read_pos(bytesRead = PR_Read(oldFD, buf, BUFSIZ)) !=
         0) {
    // PR_Write promises never to do a short write
    int32_t bytesWritten = PR_Write(newFD, buf, bytesRead);
    if (fb_xpcom_lfu2_copy_bytes_neg(bytesWritten) != 0) {
      return NSRESULT_FOR_ERRNO();
    }
    NS_ASSERTION(bytesWritten == bytesRead, "short PR_Write?");
  }

  // Record error if PR_Read() failed.
  // Must be done before any other I/O which may reset errno.
  if (fb_xpcom_lfu2_copy_read_neg(bytesRead) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
#else
  while ((bytesRead = PR_Read(oldFD, buf, BUFSIZ)) > 0) {
    // PR_Write promises never to do a short write
    int32_t bytesWritten = PR_Write(newFD, buf, bytesRead);
    if (bytesWritten < 0) {
      return NSRESULT_FOR_ERRNO();
    }
    NS_ASSERTION(bytesWritten == bytesRead, "short PR_Write?");
  }

  // TODO/FIXME: If CIFS (and NFS?) may force read/write to return EINTR,
  // we are better off to prepare for retrying. But we need confirmation if
  // EINTR is returned.

  // Record error if PR_Read() failed.
  // Must be done before any other I/O which may reset errno.
  if (bytesRead < 0) {
    return NSRESULT_FOR_ERRNO();
  }
#endif
  return NS_OK;
}

#ifdef XP_DARWIN
nsresult CopyFastDarwin(int aSrcFd, int aDstFd) {
  return fcopyfile(aSrcFd, aDstFd, nullptr, COPYFILE_DATA) == 0
             ? NS_OK
             : NSRESULT_FOR_ERRNO();
}
#endif  // XP_DARWIN

#ifdef XP_LINUX
nsresult CopyFastLinux(int aSrcFd, int aDstFd) {
  // sendfile() does not return 0 once the input is fully drained: a further
  // call instead fails with EINVAL. So track the number of bytes written.
  struct stat srcStat;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_copy_fstat_failed(fstat(aSrcFd, &srcStat)) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
  off_t remaining = srcStat.st_size;
  while (fb_xpcom_lfu2_copy_rem_bytes(static_cast<int64_t>(remaining)) != 0) {
    ssize_t n = sendfile(aDstFd, aSrcFd, nullptr, SSIZE_MAX);
    if (fb_xpcom_lfu2_copy_wrote_pos(static_cast<int64_t>(n)) != 0) {
      remaining -= n;
    } else if (fb_xpcom_lfu2_copy_not_eintr(static_cast<int64_t>(n), errno,
                                            EINTR) != 0) {
      return NSRESULT_FOR_ERRNO();
    }
  }
#else
  if (fstat(aSrcFd, &srcStat) != 0) return NSRESULT_FOR_ERRNO();
  off_t remaining = srcStat.st_size;
  while (remaining > 0) {
    ssize_t n = sendfile(aDstFd, aSrcFd, nullptr, SSIZE_MAX);
    if (n > 0) {
      remaining -= n;
    } else if (!(n < 0 && errno == EINTR)) {
      return NSRESULT_FOR_ERRNO();
    }
  }
#endif
  return NS_OK;
}
#endif  // XP_LINUX

// Native, fast implementation of file copy.
// Returns NS_OK in case of success, an NS_ERROR otherwise, which could indicate
// that either there is no native fast copy implementation for this platform,
// or, if there is one, that it failed.
nsresult CopyToFast(int aSrcFd, int aDstFd) {
  nsresult result = NS_ERROR_FAILURE;
#if defined(XP_LINUX) || defined(XP_DARWIN)
  // Only attempt in the parent process. Content-process sandboxes prohibit
  // these calls and crash rather than returning an error:
  // - Linux: sendfile is not in the seccomp-bpf allowlist; an unrecognised
  //   syscall triggers SIGSYS (security/sandbox/linux/SandboxFilter.cpp,
  //   InvalidSyscall).
  // - macOS: fcopyfile is not allowed by Seatbelt; violations abort the
  //   process (security/sandbox/mac/SandboxPolicyContent.h).
  if (XRE_IsParentProcess()) [[likely]] {
#  if defined(XP_LINUX)
    result = CopyFastLinux(aSrcFd, aDstFd);
#  elif defined(XP_DARWIN)
    result = CopyFastDarwin(aSrcFd, aDstFd);
#  endif
  }
#endif
  return result;
}

}  // namespace

NS_IMETHODIMP
nsLocalFile::CopyToNative(nsIFile* aNewParent, const nsACString& aNewName) {
  nsresult rv;
  // check to make sure that this has been initialized properly
  CHECK_mPath();

  // we copy the parent here so 'aNewParent' remains immutable
  nsCOMPtr<nsIFile> workParent;
  if (aNewParent) {
    rv = aNewParent->Clone(getter_AddRefs(workParent));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_copyto_clone_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
  } else {
    rv = GetParent(getter_AddRefs(workParent));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_parent_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
  }

  // check to see if we are a directory or if we are a file
  bool isDirectory;
  rv = IsDirectory(&isDirectory);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_copyto_isdir_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  nsAutoCString newPathName;
  if (isDirectory) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_move_name_nonempty(aNewName.IsEmpty() ? 1 : 0)) {
#else
    if (!aNewName.IsEmpty()) {
#endif
      rv = workParent->AppendNative(aNewName);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu2_ct_app_name_failed(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
#else
      if (NS_FAILED(rv)) {
        return rv;
      }
#endif
    } else {
      rv = GetNativeLeafName(newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu2_ct_leaf_failed(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
#else
      if (NS_FAILED(rv)) {
        return rv;
      }
#endif
      rv = workParent->AppendNative(newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu2_ct_app_leaf_failed(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
#else
      if (NS_FAILED(rv)) {
        return rv;
      }
#endif
    }
    rv = CopyDirectoryTo(workParent);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_copydir_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif
  } else {
    rv = GetNativeTargetPathName(workParent, aNewName, newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_target_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

#ifdef DEBUG_blizzard
    printf("nsLocalFile::CopyTo() %s -> %s\n", mPath.get(), newPathName.get());
#endif

    // actually create the file.
    auto* newFile = new nsLocalFile();
    nsCOMPtr<nsIFile> fileRef(newFile);  // release on exit

    rv = newFile->InitWithNativePath(newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_copyto_init_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

    // get the old permissions
    uint32_t myPerms = 0;
    rv = GetPermissions(&myPerms);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_perms_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

    // Create the new file with the old file's permissions, even if write
    // permission is missing.  We can't create with write permission and
    // then change back to myPerm on all filesystems (FAT on Linux, e.g.).
    // But we can write to a read-only file on all Unix filesystems if we
    // open it successfully for writing.

    PRFileDesc* newFD;
    rv = newFile->CreateAndKeepOpen(
        NORMAL_FILE_TYPE, PR_WRONLY | PR_CREATE_FILE | PR_TRUNCATE, myPerms,
        /* aSkipAncestors = */ false, &newFD);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_create_failed(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

    // open the old file, too
    bool specialFile;
    rv = IsSpecial(&specialFile);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_special_failed(static_cast<uint32_t>(rv)) != 0) {
      PR_Close(newFD);
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      PR_Close(newFD);
      return rv;
    }
#endif
    if (specialFile) {
#ifdef DEBUG
      printf("Operation not supported: %s\n", mPath.get());
#endif
      // make sure to clean up properly
      PR_Close(newFD);
      return NS_OK;
    }

#if defined(XP_MACOSX)
    bool quarantined = true;
    (void)HasXAttr("com.apple.quarantine"_ns, &quarantined);
#endif

    PRFileDesc* oldFD;
    rv = OpenNSPRFileDesc(PR_RDONLY, myPerms, &oldFD);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_open_failed(static_cast<uint32_t>(rv)) != 0) {
      // make sure to clean up properly
      PR_Close(newFD);
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      // make sure to clean up properly
      PR_Close(newFD);
      return rv;
    }
#endif

    // record PR_Write()/copy and close errors for better error message later.
    nsresult saved_copy_error = NS_OK;
    nsresult saved_read_close_error = NS_OK;
    nsresult saved_write_close_error = NS_OK;

    // If possible, use fast, native functions, instead of naive read/write
    // implementation.
    // This prevents unncessary copies from kernel memory to user memory.
    // Keep the old implementation as a fallback in case the operation fails.
    int srcFd = PR_FileDesc2NativeHandle(oldFD);
    int dstFd = PR_FileDesc2NativeHandle(newFD);
    saved_copy_error = CopyToFast(srcFd, dstFd);
    // If CopyToFast failed (because it is not implemented on this platform, or
    // because an error happened) use the naive copy file function as a fallback
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_saved_copy_fail(
            static_cast<uint32_t>(saved_copy_error)) != 0) {
      // Seek both fds back to the start and truncate the dest in case of a
      // partial write, then fall through to the read/write loop.
      PR_Seek64(oldFD, 0, PR_SEEK_SET);
      if (fb_xpcom_lfu2_ct_ftrunc_ok(ftruncate(dstFd, 0)) != 0) {
#else
    if (NS_FAILED(saved_copy_error)) {
      // Seek both fds back to the start and truncate the dest in case of a
      // partial write, then fall through to the read/write loop.
      PR_Seek64(oldFD, 0, PR_SEEK_SET);
      if (ftruncate(dstFd, 0) == 0) {
#endif
        PR_Seek64(newFD, 0, PR_SEEK_SET);
        saved_copy_error = CopyToFallback(oldFD, newFD);
      } else {
        // Truncate failed: give up
        saved_copy_error = NSRESULT_FOR_ERRNO();
      }
    }

    // DONE: Errors of close can occur.  Read man page of
    // close(2);
    // This is likely to happen if the file system is remote file
    // system (NFS, CIFS, etc.) and network outage occurs.
    // At least, we should tell the user that filesystem/disk is
    // hosed (possibly due to network error, hard disk failure,
    // etc.) so that users can take remedial action.

    // close the files
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_close_new_fail(PR_Close(newFD)) != 0) {
#else
    if (PR_Close(newFD) < 0) {
#endif
      saved_write_close_error = NSRESULT_FOR_ERRNO();
#if DEBUG
      // This error merits printing.
      fprintf(stderr, "ERROR: PR_Close(newFD) returned error. errno = %d\n",
              errno);
#endif
    }
#if defined(XP_MACOSX)
    else if (!quarantined) {
      // If the original file was not in quarantine, lift the quarantine that
      // file creation added because of LSFileQuarantineEnabled.
      (void)newFile->DelXAttr("com.apple.quarantine"_ns);
    }
#endif  // defined(XP_MACOSX)

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_close_old_fail(PR_Close(oldFD)) != 0) {
#else
    if (PR_Close(oldFD) < 0) {
#endif
      saved_read_close_error = NSRESULT_FOR_ERRNO();
#if DEBUG
      fprintf(stderr, "ERROR: PR_Close(oldFD) returned error. errno = %d\n",
              errno);
#endif
    }

    // Let us report the failure to write and read.
    // check for write/read error after cleaning up
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_ct_err_not_ok(static_cast<uint32_t>(saved_copy_error)) !=
        0) {
      return saved_copy_error;
    }
#else
    if (saved_copy_error != NS_OK) {
      return saved_copy_error;
    }
#endif
    if (saved_write_close_error != NS_OK) {
      return saved_write_close_error;
    }
    if (saved_read_close_error != NS_OK) {
      return saved_read_close_error;
    }
  }
  return rv;
}

NS_IMETHODIMP
nsLocalFile::CopyToFollowingLinksNative(nsIFile* aNewParent,
                                        const nsACString& aNewName) {
  return CopyToNative(aNewParent, aNewName);
}

NS_IMETHODIMP
nsLocalFile::MoveToNative(nsIFile* aNewParent, const nsACString& aNewName) {
  nsresult rv;

  // check to make sure that this has been initialized properly
  CHECK_mPath();

  // check to make sure that we have a new parent
  nsAutoCString newPathName;
  rv = GetNativeTargetPathName(aNewParent, aNewName, newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_mv_target_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  if (!FilePreferences::IsAllowedPath(newPathName)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

  // try for atomic rename, falling back to copy/delete
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_mv_rename_failed(
          rename(mPath.get(), newPathName.get())) != 0) {
#else
  if (rename(mPath.get(), newPathName.get()) < 0) {
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_is_exdev(errno, EXDEV) != 0) {
#else
    if (errno == EXDEV) {
#endif
      rv = CopyToNative(aNewParent, aNewName);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu3_move_copy_ok(static_cast<uint32_t>(rv))) {
#else
      if (NS_SUCCEEDED(rv)) {
#endif
        rv = Remove(true);
      }
    } else {
      rv = NSRESULT_FOR_ERRNO();
    }
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_move_adjust_ok(static_cast<uint32_t>(rv))) {
#else
  if (NS_SUCCEEDED(rv)) {
#endif
    // Adjust this
    mPath = newPathName;
  }
  return rv;
}

NS_IMETHODIMP
nsLocalFile::MoveToFollowingLinksNative(nsIFile* aNewParent,
                                        const nsACString& aNewName) {
  return MoveToNative(aNewParent, aNewName);
}

NS_IMETHODIMP
nsLocalFile::Remove(bool aRecursive, uint32_t* aRemoveCount) {
  CHECK_mPath();

  bool isLink = false;
  nsresult rv = IsSymlink(&isLink);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_rm_islink_fail(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  // only check to see if we have a directory if it isn't a link
  bool isDir = false;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_rm_not_link(isLink ? 1 : 0)) {
#else
  if (!isLink) {
#endif
    rv = IsDirectory(&isDir);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_rm_isdir_fail(static_cast<uint32_t>(rv))) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }
  }

  if (isDir) {
    if (aRecursive) {
      RefPtr<nsDirEnumeratorUnix> dirEnum;
      rv = nsDirEnumeratorUnix::Create(this, dirEnum);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_lfu3_rm_direnum_fail(static_cast<uint32_t>(rv))) {
#else
      if (NS_FAILED(rv)) {
#endif
        return rv;
      }

      nsCOMPtr<nsIFile> file;
      while (NS_SUCCEEDED(dirEnum->GetNextFile(getter_AddRefs(file))) && file) {
        file->Remove(aRecursive, aRemoveCount);
      }
    }

    rv = NSRESULT_FOR_RETURN(rmdir(mPath.get()));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_rm_rmdir_fail(static_cast<uint32_t>(rv))) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }
  } else {
    rv = NSRESULT_FOR_RETURN(unlink(mPath.get()));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu3_rm_unlink_fail(static_cast<uint32_t>(rv))) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }
  }

  if (aRemoveCount) {
    *aRemoveCount += 1;
  }

  return rv;
}

nsresult nsLocalFile::GetTimeImpl(PRTime* aTime,
                                  nsLocalFile::TimeField aTimeField,
                                  bool aFollowLinks) {
  CHECK_mPath();
  if (NS_WARN_IF(!aTime)) {
    return NS_ERROR_INVALID_ARG;
  }

  using StatFn = int (*)(const char*, struct STAT*);
  StatFn statFn = aFollowLinks ? &STAT : &LSTAT;

  struct STAT fileStats {};
  if (statFn(mPath.get(), &fileStats) < 0) {
    return NSRESULT_FOR_ERRNO();
  }

  struct timespec* timespec;
  switch (aTimeField) {
    case TimeField::AccessedTime:
#if (defined(__APPLE__) && defined(__MACH__))
      timespec = &fileStats.st_atimespec;
#else
      timespec = &fileStats.st_atim;
#endif
      break;

    case TimeField::ModifiedTime:
#if (defined(__APPLE__) && defined(__MACH__))
      timespec = &fileStats.st_mtimespec;
#else
      timespec = &fileStats.st_mtim;
#endif
      break;

    default:
      MOZ_CRASH("Unknown TimeField");
  }

  *aTime = TimespecToMillis(*timespec);

  return NS_OK;
}

nsresult nsLocalFile::SetTimeImpl(PRTime aTime,
                                  nsLocalFile::TimeField aTimeField,
                                  bool aFollowLinks) {
  CHECK_mPath();

  using UtimesFn = int (*)(const char*, const timeval*);
  UtimesFn utimesFn = &utimes;

#if HAVE_LUTIMES
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_utimes_nofollow(aFollowLinks ? 1 : 0)) {
#else
  if (!aFollowLinks) {
#endif
    utimesFn = &lutimes;
  }
#endif

  if (aTime == 0) {
    aTime = PR_Now();
  }

  // We only want to write to a single field (accessed time or modified time),
  // but utimes() doesn't let you omit one. If you do, it will set that field to
  // the current time, which is not what we want.
  //
  // So what we do is write to both fields, but copy one of the fields from our
  // cached stat structure.
  //
  // If we are writing to the accessed time field, then we want to copy the
  // modified time and vice versa.

  timeval times[2];

#ifdef MOZ_FIREBLOOD_GECKO
  const size_t writeIndex =
      fb_xpcom_lfu_write_time_index(aTimeField == TimeField::AccessedTime ? 1 : 0);
  const size_t copyIndex =
      fb_xpcom_lfu_copy_time_index(aTimeField == TimeField::AccessedTime ? 1 : 0);
#else
  const size_t writeIndex = aTimeField == TimeField::AccessedTime ? 0 : 1;
  const size_t copyIndex = aTimeField == TimeField::AccessedTime ? 1 : 0;
#endif

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_mtime_stat_fail(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#if (defined(__APPLE__) && defined(__MACH__))
  auto* copyFrom = aTimeField == TimeField::AccessedTime
                       ? &statInfo.st_mtimespec
                       : &statInfo.st_atimespec;
#else
  auto* copyFrom = aTimeField == TimeField::AccessedTime ? &statInfo.st_mtim
                                                         : &statInfo.st_atim;
#endif

  times[copyIndex].tv_sec = copyFrom->tv_sec;
#ifdef MOZ_FIREBLOOD_GECKO
  times[copyIndex].tv_usec =
      fb_xpcom_lfu_nsec_to_usec(static_cast<int64_t>(copyFrom->tv_nsec));
  times[writeIndex].tv_sec = fb_xpcom_lfu_time_sec(aTime, PR_MSEC_PER_SEC);
  times[writeIndex].tv_usec =
      fb_xpcom_lfu_time_usec(aTime, PR_MSEC_PER_SEC, PR_USEC_PER_MSEC);
#else
  times[copyIndex].tv_usec = copyFrom->tv_nsec / 1000;

  times[writeIndex].tv_sec = aTime / PR_MSEC_PER_SEC;
  times[writeIndex].tv_usec = (aTime % PR_MSEC_PER_SEC) * PR_USEC_PER_MSEC;
#endif

  int result = utimesFn(mPath.get(), times);
  return NSRESULT_FOR_RETURN(result);
}

NS_IMETHODIMP
nsLocalFile::GetLastAccessedTime(PRTime* aLastAccessedTime) {
  return GetTimeImpl(aLastAccessedTime, TimeField::AccessedTime,
                     /* follow links? */ true);
}

NS_IMETHODIMP
nsLocalFile::SetLastAccessedTime(PRTime aLastAccessedTime) {
  return SetTimeImpl(aLastAccessedTime, TimeField::AccessedTime,
                     /* follow links? */ true);
}

NS_IMETHODIMP
nsLocalFile::GetLastAccessedTimeOfLink(PRTime* aLastAccessedTime) {
  return GetTimeImpl(aLastAccessedTime, TimeField::AccessedTime,
                     /* follow links? */ false);
}

NS_IMETHODIMP
nsLocalFile::SetLastAccessedTimeOfLink(PRTime aLastAccessedTime) {
  return SetTimeImpl(aLastAccessedTime, TimeField::AccessedTime,
                     /* follow links? */ false);
}

NS_IMETHODIMP
nsLocalFile::GetLastModifiedTime(PRTime* aLastModTime) {
  return GetTimeImpl(aLastModTime, TimeField::ModifiedTime,
                     /* follow links? */ true);
}

NS_IMETHODIMP
nsLocalFile::SetLastModifiedTime(PRTime aLastModTime) {
  return SetTimeImpl(aLastModTime, TimeField::ModifiedTime,
                     /* follow links ? */ true);
}

NS_IMETHODIMP
nsLocalFile::GetLastModifiedTimeOfLink(PRTime* aLastModTimeOfLink) {
  return GetTimeImpl(aLastModTimeOfLink, TimeField::ModifiedTime,
                     /* follow link? */ false);
}

NS_IMETHODIMP
nsLocalFile::SetLastModifiedTimeOfLink(PRTime aLastModTimeOfLink) {
  return SetTimeImpl(aLastModTimeOfLink, TimeField::ModifiedTime,
                     /* follow links? */ false);
}

NS_IMETHODIMP
nsLocalFile::GetCreationTime(PRTime* aCreationTime) {
  return GetCreationTimeImpl(aCreationTime, true);
}

NS_IMETHODIMP
nsLocalFile::GetCreationTimeOfLink(PRTime* aCreationTimeOfLink) {
  return GetCreationTimeImpl(aCreationTimeOfLink, false);
}

nsresult nsLocalFile::GetCreationTimeImpl(PRTime* aCreationTime,
                                          bool aFollowLinks) {
  CHECK_mPath();
  if (NS_WARN_IF(!aCreationTime)) {
    return NS_ERROR_INVALID_ARG;
  }

#if defined(_DARWIN_FEATURE_64_BIT_INODE)
  using StatFn = int (*)(const char*, struct STAT*);
  StatFn statFn = aFollowLinks ? &STAT : &LSTAT;

  struct STAT fileStats {};
  if (statFn(mPath.get(), &fileStats) < 0) {
    return NSRESULT_FOR_ERRNO();
  }

  *aCreationTime = TimespecToMillis(fileStats.st_birthtimespec);
  return NS_OK;
#else
  return NS_ERROR_NOT_IMPLEMENTED;
#endif
}

/*
 * Only send back permissions bits: maybe we want to send back the whole
 * mode_t to permit checks against other file types?
 */

#ifdef MOZ_FIREBLOOD_GECKO
#  define NORMALIZE_PERMS(mode) \
    fb_xpcom_lfu_normalize_perms(static_cast<uint32_t>(mode))
#else
#  define NORMALIZE_PERMS(mode) ((mode) & (S_IRWXU | S_IRWXG | S_IRWXO))
#endif

NS_IMETHODIMP
nsLocalFile::GetPermissions(uint32_t* aPermissions) {
  if (NS_WARN_IF(!aPermissions)) {
    return NS_ERROR_INVALID_ARG;
  }

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_perm_stat_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  *aPermissions = NORMALIZE_PERMS(statInfo.st_mode);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetPermissionsOfLink(uint32_t* aPermissionsOfLink) {
  CHECK_mPath();
  if (NS_WARN_IF(!aPermissionsOfLink)) {
    return NS_ERROR_INVALID_ARG;
  }

  struct STAT sbuf;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_perm_lstat_failed(LSTAT(mPath.get(), &sbuf)) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
#else
  if (LSTAT(mPath.get(), &sbuf) == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#endif
  *aPermissionsOfLink = NORMALIZE_PERMS(sbuf.st_mode);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::SetPermissions(uint32_t aPermissions) {
  CHECK_mPath();

  /*
   * Race condition here: we should use fchmod instead, there's no way to
   * guarantee the name still refers to the same file.
   */
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_perm_chmod_ok(chmod(mPath.get(), aPermissions)) != 0) {
    return NS_OK;
  }
#else
  if (chmod(mPath.get(), aPermissions) >= 0) {
    return NS_OK;
  }
#endif
#if defined(ANDROID) && defined(STATFS)
  // For the time being, this is restricted for use by Android, but we
  // will figure out what to do for all platforms in bug 638503
  struct STATFS sfs;
  if (STATFS(mPath.get(), &sfs) < 0) {
    return NSRESULT_FOR_ERRNO();
  }

  // if this is a FAT file system we can't set file permissions
  if (sfs.f_type == MSDOS_SUPER_MAGIC) {
    return NS_OK;
  }
#endif
  return NSRESULT_FOR_ERRNO();
}

NS_IMETHODIMP
nsLocalFile::SetPermissionsOfLink(uint32_t aPermissions) {
  // There isn't a consistent mechanism for doing this on UNIX platforms. We
  // might want to carefully implement this in the future though.
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
nsLocalFile::GetFileSize(int64_t* aFileSize) {
  if (NS_WARN_IF(!aFileSize)) {
    return NS_ERROR_INVALID_ARG;
  }
  *aFileSize = 0;

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_fsize_stat_failed(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }

  if (fb_xpcom_lfu2_fsize_not_dir(static_cast<uint32_t>(statInfo.st_mode)) !=
      0) {
    *aFileSize = (int64_t)statInfo.st_size;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }

  if (!S_ISDIR(statInfo.st_mode)) {
    *aFileSize = (int64_t)statInfo.st_size;
  }
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::SetFileSize(int64_t aFileSize) {
  CHECK_mPath();

#if defined(ANDROID)
  /* no truncate on bionic */
  int fd = open(mPath.get(), O_WRONLY);
  if (fd == -1) {
    return NSRESULT_FOR_ERRNO();
  }

  int ret = ftruncate(fd, (off_t)aFileSize);
  close(fd);

  if (ret == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#elif defined(HAVE_TRUNCATE64)
#  ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_trunc_failed(
          truncate64(mPath.get(), (off64_t)aFileSize)) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
#  else
  if (truncate64(mPath.get(), (off64_t)aFileSize) == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#  endif
#else
  off_t size = (off_t)aFileSize;
#  ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_trunc_failed(truncate(mPath.get(), size)) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
#  else
  if (truncate(mPath.get(), size) == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#  endif
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetFileSizeOfLink(int64_t* aFileSize) {
  CHECK_mPath();
  if (NS_WARN_IF(!aFileSize)) {
    return NS_ERROR_INVALID_ARG;
  }

  struct STAT sbuf;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_fsize_lstat_failed(LSTAT(mPath.get(), &sbuf)) != 0) {
    return NSRESULT_FOR_ERRNO();
  }
#else
  if (LSTAT(mPath.get(), &sbuf) == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#endif

  *aFileSize = (int64_t)sbuf.st_size;
  return NS_OK;
}

#if defined(USE_LINUX_QUOTACTL)
/*
 * Searches /proc/self/mountinfo for given device (Major:Minor),
 * returns exported name from /dev
 *
 * Fails when /proc/self/mountinfo or diven device don't exist.
 */
static bool GetDeviceName(unsigned int aDeviceMajor, unsigned int aDeviceMinor,
                          nsACString& aDeviceName) {
  bool ret = false;

  const int kMountInfoLineLength = 200;
  const int kMountInfoDevPosition = 6;

  char mountinfoLine[kMountInfoLineLength];
  char deviceNum[kMountInfoLineLength];

  SprintfLiteral(deviceNum, "%u:%u", aDeviceMajor, aDeviceMinor);

  FILE* f = fopen("/proc/self/mountinfo", "rt");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_mountinfo_no_file(f ? 1 : 0)) {
#else
  if (!f) {
#endif
    return ret;
  }

  // Expects /proc/self/mountinfo in format:
  // 'ID ID major:minor root mountpoint flags - type devicename flags'
  while (fgets(mountinfoLine, kMountInfoLineLength, f)) {
    char* p_dev = strstr(mountinfoLine, deviceNum);

    for (int i = 0; i < kMountInfoDevPosition && p_dev; ++i) {
      p_dev = strchr(p_dev, ' ');
      if (p_dev) {
        p_dev++;
      }
    }

    if (p_dev) {
      char* p_dev_end = strchr(p_dev, ' ');
      if (p_dev_end) {
        *p_dev_end = '\0';
        aDeviceName.Assign(p_dev);
        ret = true;
        break;
      }
    }
  }

  fclose(f);
  return ret;
}
#endif

#if defined(USE_LINUX_QUOTACTL)
template <typename StatInfoFunc, typename QuotaInfoFunc>
nsresult nsLocalFile::GetDiskInfo(StatInfoFunc&& aStatInfoFunc,
                                  QuotaInfoFunc&& aQuotaInfoFunc,
                                  int64_t* aResult)
#else
template <typename StatInfoFunc>
nsresult nsLocalFile::GetDiskInfo(StatInfoFunc&& aStatInfoFunc,
                                  int64_t* aResult)
#endif
{
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  // These systems have the operations necessary to check disk space.

#ifdef STATFS

  // check to make sure that mPath is properly initialized
  CHECK_mPath();

  struct STATFS fs_buf;

  /*
   * Members of the STATFS struct that you should know about:
   * F_BSIZE = block size on disk.
   * f_bavail = number of free blocks available to a non-superuser.
   * f_bfree = number of total free blocks in file system.
   * f_blocks = number of total used or free blocks in file system.
   */

  if (STATFS(mPath.get(), &fs_buf) < 0) {
    // The call to STATFS failed.
#  ifdef DEBUG
    printf("ERROR: GetDiskInfo: STATFS call FAILED. \n");
#  endif
    return NS_ERROR_FAILURE;
  }

  CheckedInt64 statfsResult = std::forward<StatInfoFunc>(aStatInfoFunc)(fs_buf);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_statfs_invalid(statfsResult.isValid() ? 1 : 0)) {
#else
  if (!statfsResult.isValid()) {
#endif
    return NS_ERROR_CANNOT_CONVERT_DATA;
  }

  // Assign statfsResult to *aResult in case one of the quota calls fails.
  *aResult = statfsResult.value();

#  if defined(USE_LINUX_QUOTACTL)

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_quota_stat_fail(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  nsAutoCString deviceName;
  if (!GetDeviceName(major(statInfo.st_dev), minor(statInfo.st_dev),
                     deviceName)) {
    // Returns info from statfs
    return NS_OK;
  }

  struct dqblk dq;
  if (!quotactl(QCMD(Q_GETQUOTA, USRQUOTA), deviceName.get(), getuid(),
                (caddr_t)&dq)
#    ifdef QIF_BLIMITS
      && dq.dqb_valid & QIF_BLIMITS
#    endif
      && dq.dqb_bhardlimit) {
    CheckedInt64 quotaResult = std::forward<QuotaInfoFunc>(aQuotaInfoFunc)(dq);
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_quota_invalid(quotaResult.isValid() ? 1 : 0)) {
#else
  if (!quotaResult.isValid()) {
#endif
      // Returns info from statfs
      return NS_OK;
    }

    if (quotaResult.value() < *aResult) {
      *aResult = quotaResult.value();
    }
  }
#  endif  // defined(USE_LINUX_QUOTACTL)

#  ifdef DEBUG_DISK_SPACE
  printf("DiskInfo: %lu bytes\n", *aResult);
#  endif

  return NS_OK;

#else  // STATFS
  /*
   * This platform doesn't have statfs or statvfs.  I'm sure that there's
   * a way to check for free disk space and disk capacity on platforms that
   * don't have statfs (I'm SURE they have df, for example).
   *
   * Until we figure out how to do that, lets be honest and say that this
   * command isn't implemented properly for these platforms yet.
   */
#  ifdef DEBUG
  printf("ERROR: GetDiskInfo: Not implemented for plaforms without statfs.\n");
#  endif
  return NS_ERROR_NOT_IMPLEMENTED;

#endif  // STATFS
}

NS_IMETHODIMP
nsLocalFile::GetDiskSpaceAvailable(int64_t* aDiskSpaceAvailable) {
#ifdef STATFS
  return GetDiskInfo(
      [](const struct STATFS& aStatInfo) {
        return aStatInfo.f_bavail * static_cast<uint64_t>(aStatInfo.F_BSIZE);
      },
#  if defined(USE_LINUX_QUOTACTL)
      [](const struct dqblk& aQuotaInfo) -> uint64_t {
        // dqb_bhardlimit is count of BLOCK_SIZE blocks, dqb_curspace is bytes
        const uint64_t hardlimit = aQuotaInfo.dqb_bhardlimit * BLOCK_SIZE;
        if (hardlimit > aQuotaInfo.dqb_curspace) {
          return hardlimit - aQuotaInfo.dqb_curspace;
        }
        return 0;
      },
#  endif
      aDiskSpaceAvailable);
#else
#  ifdef DEBUG
  printf(
      "ERROR: GetDiskSpaceAvailable: Not implemented for plaforms without "
      "statfs.\n");
#  endif
  return NS_ERROR_NOT_IMPLEMENTED;
#endif
}

NS_IMETHODIMP
nsLocalFile::GetDiskCapacity(int64_t* aDiskCapacity) {
#ifdef STATFS
  return GetDiskInfo(
      [](const struct STATFS& aStatInfo) {
        return aStatInfo.f_blocks * static_cast<uint64_t>(aStatInfo.F_BSIZE);
      },
#  if defined(USE_LINUX_QUOTACTL)
      [](const struct dqblk& aQuotaInfo) {
        // dqb_bhardlimit is count of BLOCK_SIZE blocks
        return aQuotaInfo.dqb_bhardlimit * BLOCK_SIZE;
      },
#  endif
      aDiskCapacity);
#else
#  ifdef DEBUG
  printf(
      "ERROR: GetDiskCapacity: Not implemented for plaforms without "
      "statfs.\n");
#  endif
  return NS_ERROR_NOT_IMPLEMENTED;
#endif
}

NS_IMETHODIMP
nsLocalFile::GetParent(nsIFile** aParent) {
  CHECK_mPath();
  if (NS_WARN_IF(!aParent)) {
    return NS_ERROR_INVALID_ARG;
  }
  *aParent = nullptr;

  // if '/' we are at the top of the volume, return null
  if (mPath.EqualsLiteral("/")) {
    return NS_OK;
  }

  char* buffer = mPath.BeginWriting();
  // find the last significant slash in buffer
  char* slashp = strrchr(buffer, '/');
  NS_ASSERTION(slashp, "non-canonical path?");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu3_no_slashp(slashp ? 1 : 0)) {
#else
  if (!slashp) {
#endif
    return NS_ERROR_FILE_INVALID_PATH;
  }

  // for the case where we are at '/'
  if (slashp == buffer) {
    slashp++;
  }

  // temporarily terminate buffer at the last significant slash
  char c = *slashp;
  *slashp = '\0';

  nsCOMPtr<nsIFile> localFile;
  nsresult rv = NS_NewNativeLocalFile(nsDependentCString(buffer),
                                      getter_AddRefs(localFile));

  // make buffer whole again
  *slashp = c;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_01(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  localFile.forget(aParent);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::Exists(bool* aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  *aResult = (access(mPath.get(), F_OK) == 0);
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsWritable(bool* aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  *aResult = (access(mPath.get(), W_OK) == 0);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_is_access_ok_or_eacces(*aResult ? 1 : 0, errno, EACCES) !=
      0) {
    return NS_OK;
  }
#else
  if (*aResult || errno == EACCES) {
    return NS_OK;
  }
#endif
  return NSRESULT_FOR_ERRNO();
}

NS_IMETHODIMP
nsLocalFile::IsReadable(bool* aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  *aResult = (access(mPath.get(), R_OK) == 0);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_is_access_ok_or_eacces(*aResult ? 1 : 0, errno, EACCES) !=
      0) {
    return NS_OK;
  }
#else
  if (*aResult || errno == EACCES) {
    return NS_OK;
  }
#endif
  return NSRESULT_FOR_ERRNO();
}

NS_IMETHODIMP
nsLocalFile::IsExecutable(bool* aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  // Check extension (bug 663899). On certain platforms, the file
  // extension may cause the OS to treat it as executable regardless of
  // the execute bit, such as .jar on Mac OS X. We borrow the code from
  // nsLocalFileWin, slightly modified.

  // Don't be fooled by symlinks.
  bool symLink;
  nsresult rv = IsSymlink(&symLink);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_02(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  nsAutoString path;
  if (symLink) {
    GetTarget(path);
  } else {
    GetPath(path);
  }

  int32_t dotIdx = path.RFindChar(char16_t('.'));
  if (dotIdx != kNotFound) {
    // Search for any of the set of executable extensions.
    static const char* const executableExts[] = {
#ifdef MOZ_WIDGET_COCOA
        ".afploc",  // Can point to other files.
#endif
        ".air",  // Adobe AIR installer
#ifdef MOZ_WIDGET_COCOA
        ".atloc",     // Can point to other files.
        ".command",   // Mac script
        ".fileloc",   // File location files can be used to point to other
                      // files.
        ".ftploc",    // Can point to other files.
        ".inetloc",   // Shouldn't be able to do the same, but can, due to
                      // macOS vulnerabilities.
        ".terminal",  // macOS Terminal app configuration files
#endif
        ".jar"  // java application bundle
    };
    nsDependentSubstring ext = Substring(path, dotIdx);
    for (auto executableExt : executableExts) {
      if (ext.EqualsIgnoreCase(executableExt)) {
        // Found a match.  Set result and quit.
        *aResult = true;
        return NS_OK;
      }
    }
  }

#ifdef MOZ_WIDGET_COCOA
  // Certain Mac applications, such as Classic applications, which
  // run under Rosetta, might not have the +x mode bit but are still
  // considered to be executable by Launch Services (bug 646748).
  CFURLRef url;
  if (NS_FAILED(GetCFURL(&url))) {
    return NS_ERROR_FAILURE;
  }

  CFBooleanRef isApp = nullptr;
  *aResult = ::CFURLCopyResourcePropertyForKey(url, kCFURLIsApplicationKey,
                                               &isApp, nullptr) &&
             (isApp == kCFBooleanTrue);
  ::CFRelease(url);
  if (isApp) {
    ::CFRelease(isApp);
  }
  if (*aResult) {
    return NS_OK;
  }
#endif

  // Then check the execute bit.
  *aResult = (access(mPath.get(), X_OK) == 0);
#ifdef SOLARIS
  // On Solaris, access will always return 0 for root user, however
  // the file is only executable if S_IXUSR | S_IXGRP | S_IXOTH is set.
  // See bug 351950, https://bugzilla.mozilla.org/show_bug.cgi?id=351950
  if (*aResult) {
    struct STAT buf;

    *aResult = (STAT(mPath.get(), &buf) == 0);
    if (*aResult || errno == EACCES) {
      *aResult = *aResult && (buf.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH));
      return NS_OK;
    }

    return NSRESULT_FOR_ERRNO();
  }
#endif
  if (*aResult || errno == EACCES) {
    return NS_OK;
  }
  return NSRESULT_FOR_ERRNO();
}

NS_IMETHODIMP
nsLocalFile::IsDirectory(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  *aResult = false;

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_03(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  *aResult =
      fb_xpcom_lfu_is_dir_mode(static_cast<uint32_t>(statInfo.st_mode)) != 0;
#else
  *aResult = S_ISDIR(statInfo.st_mode);
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsFile(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }
  *aResult = false;

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_04(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  *aResult =
      fb_xpcom_lfu_is_reg_mode(static_cast<uint32_t>(statInfo.st_mode)) != 0;
#else
  *aResult = S_ISREG(statInfo.st_mode);
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsHidden(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }
  nsACString::const_iterator begin, end;
  LocateNativeLeafName(begin, end);
#ifdef MOZ_FIREBLOOD_GECKO
  *aResult = fb_xpcom_lfu_is_dot_char(static_cast<uint8_t>(*begin)) != 0;
#else
  *aResult = (*begin == '.');
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsSymlink(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }
  CHECK_mPath();

  struct STAT symStat;
  if (LSTAT(mPath.get(), &symStat) == -1) {
    return NSRESULT_FOR_ERRNO();
  }
#ifdef MOZ_FIREBLOOD_GECKO
  *aResult =
      fb_xpcom_lfu_is_lnk_mode(static_cast<uint32_t>(symStat.st_mode)) != 0;
#else
  *aResult = S_ISLNK(symStat.st_mode);
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsSpecial(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  struct STAT statInfo {};
  nsresult rv = StatFile(&statInfo);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_05(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  *aResult = fb_xpcom_lfu_is_special_mode(
                 static_cast<uint32_t>(statInfo.st_mode),
#  ifdef S_ISSOCK
                 1
#  else
                 0
#  endif
                 ) != 0;
#else
  *aResult = S_ISCHR(statInfo.st_mode) || S_ISBLK(statInfo.st_mode) ||
#  ifdef S_ISSOCK
             S_ISSOCK(statInfo.st_mode) ||
#  endif
             S_ISFIFO(statInfo.st_mode);
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::Equals(nsIFile* aInFile, bool* aResult) {
  if (NS_WARN_IF(!aInFile)) {
    return NS_ERROR_INVALID_ARG;
  }
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }
  *aResult = false;

  nsAutoCString inPath;
  nsresult rv = aInFile->GetNativePath(inPath);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_06(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  // We don't need to worry about "/foo/" vs. "/foo" here
  // because trailing slashes are stripped on init.
  *aResult = !strcmp(inPath.get(), mPath.get());
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::Contains(nsIFile* aInFile, bool* aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aInFile)) {
    return NS_ERROR_INVALID_ARG;
  }
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  nsAutoCString inPath;
  nsresult rv;

  if (NS_FAILED(rv = aInFile->GetNativePath(inPath))) {
    return rv;
  }

  *aResult = false;

  ssize_t len = mPath.Length();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_contains_eq_zero(strncmp(mPath.get(), inPath.get(), len)) !=
      0) {
    // Now make sure that the |aInFile|'s path has a separator at len,
    // which implies that it has more components after len.
    if (fb_xpcom_lfu2_contains_sep(static_cast<uint8_t>(inPath[len])) != 0) {
      *aResult = true;
    }
  }
#else
  if (strncmp(mPath.get(), inPath.get(), len) == 0) {
    // Now make sure that the |aInFile|'s path has a separator at len,
    // which implies that it has more components after len.
    if (inPath[len] == '/') {
      *aResult = true;
    }
  }
#endif

  return NS_OK;
}

static nsresult ReadLinkSafe(const nsCString& aTarget, int32_t aExpectedSize,
                             nsACString& aOutBuffer) {
  // If we call readlink with a buffer size S it returns S, then we cannot tell
  // if the buffer was big enough to hold the entire path. We allocate an
  // additional byte so we can check if the buffer was large enough.
  const auto allocSize = CheckedInt<size_t>(aExpectedSize) + 1;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_alloc_invalid(allocSize.isValid() ? 1 : 0)) {
#else
  if (!allocSize.isValid()) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  auto result = aOutBuffer.BulkWrite(allocSize.value(), 0, false);
  if (result.isErr()) {
    return result.unwrapErr();
  }

  auto handle = result.unwrap();

  while (true) {
    ssize_t bytesWritten =
        readlink(aTarget.get(), handle.Elements(), handle.Length());
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_rlink_neg(static_cast<int64_t>(bytesWritten)) != 0) {
      return NSRESULT_FOR_ERRNO();
    }

    // written >= 0 so it is safe to cast to size_t.
    if (fb_xpcom_lfu2_rlink_fits(static_cast<uint64_t>(bytesWritten),
                                 static_cast<uint64_t>(handle.Length())) != 0) {
      // Target might have changed since the lstat call, or lstat might lie, see
      // bug 1791029.
      handle.Finish(bytesWritten, false);
      return NS_OK;
    }

    // The buffer was not large enough, so double it and try again.
    auto restartResult = handle.RestartBulkWrite(
        static_cast<size_t>(
            fb_xpcom_lfu2_rlink_double_cap(static_cast<uint64_t>(handle.Length()))),
        0, false);
#else
    if (bytesWritten < 0) {
      return NSRESULT_FOR_ERRNO();
    }

    // written >= 0 so it is safe to cast to size_t.
    if ((size_t)bytesWritten < handle.Length()) {
      // Target might have changed since the lstat call, or lstat might lie, see
      // bug 1791029.
      handle.Finish(bytesWritten, false);
      return NS_OK;
    }

    // The buffer was not large enough, so double it and try again.
    auto restartResult = handle.RestartBulkWrite(handle.Length() * 2, 0, false);
#endif
    if (restartResult.isErr()) {
      return restartResult.unwrapErr();
    }
  }
}

NS_IMETHODIMP
nsLocalFile::GetNativeTarget(nsACString& aResult) {
  CHECK_mPath();
  aResult.Truncate();

  struct STAT symStat;
  if (LSTAT(mPath.get(), &symStat) == -1) {
    return NSRESULT_FOR_ERRNO();
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu_is_not_lnk_mode(static_cast<uint32_t>(symStat.st_mode)) !=
      0) {
    return NS_ERROR_FILE_INVALID_PATH;
  }
#else
  if (!S_ISLNK(symStat.st_mode)) {
    return NS_ERROR_FILE_INVALID_PATH;
  }
#endif

  nsAutoCString target;
  nsresult rv = ReadLinkSafe(mPath, symStat.st_size, target);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_07(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  nsCOMPtr<nsIFile> self(this);
  int32_t maxLinks = 40;
  while (true) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu_is_symlink_limit(maxLinks--) != 0) {
      rv = NS_ERROR_FILE_UNRESOLVABLE_SYMLINK;
      break;
    }
#else
    if (maxLinks-- == 0) {
      rv = NS_ERROR_FILE_UNRESOLVABLE_SYMLINK;
      break;
    }
#endif

    if (target[0] != '/') {
      nsCOMPtr<nsIFile> parent;
      if (NS_FAILED(rv = self->GetParent(getter_AddRefs(parent)))) {
        break;
      }
      if (NS_FAILED(rv = parent->AppendRelativeNativePath(target))) {
        break;
      }
      if (NS_FAILED(rv = parent->GetNativePath(aResult))) {
        break;
      }
      self = parent;
    } else {
      aResult = target;
    }

    const nsPromiseFlatCString& flatRetval = PromiseFlatCString(aResult);

    // Any failure in testing the current target we'll just interpret
    // as having reached our destiny.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu2_tgt_lstat_fail(LSTAT(flatRetval.get(), &symStat)) != 0) {
      break;
    }

    // And of course we're done if it isn't a symlink.
    if (fb_xpcom_lfu2_tgt_not_lnk(static_cast<uint32_t>(symStat.st_mode)) !=
        0) {
      break;
    }

    nsAutoCString newTarget;
    rv = ReadLinkSafe(flatRetval, symStat.st_size, newTarget);
    if (fb_xpcom_lfu2_tgt_readlink_fail(static_cast<uint32_t>(rv)) != 0) {
      break;
    }
#else
    if (LSTAT(flatRetval.get(), &symStat) == -1) {
      break;
    }

    // And of course we're done if it isn't a symlink.
    if (!S_ISLNK(symStat.st_mode)) {
      break;
    }

    nsAutoCString newTarget;
    rv = ReadLinkSafe(flatRetval, symStat.st_size, newTarget);
    if (NS_FAILED(rv)) {
      break;
    }
#endif

    target = std::move(newTarget);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_08(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    aResult.Truncate();
  }
  return rv;
}

NS_IMETHODIMP
nsLocalFile::GetDirectoryEntriesImpl(nsIDirectoryEnumerator** aEntries) {
  RefPtr<nsDirEnumeratorUnix> dir;
  nsresult rv = nsDirEnumeratorUnix::Create(this, dir);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu2_dirent_create_fail(static_cast<uint32_t>(rv)) != 0) {
#else
  if (NS_FAILED(rv)) {
#endif
    *aEntries = nullptr;
  } else {
    dir.forget(aEntries);
  }

  return rv;
}

NS_IMETHODIMP
nsLocalFile::Load(PRLibrary** aResult) {
  CHECK_mPath();
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

#ifdef NS_BUILD_REFCNT_LOGGING
  nsTraceRefcnt::SetActivityIsLegal(false);
#endif

  *aResult = PR_LoadLibrary(mPath.get());

#ifdef NS_BUILD_REFCNT_LOGGING
  nsTraceRefcnt::SetActivityIsLegal(true);
#endif

  if (!*aResult) {
    return NS_ERROR_FAILURE;
  }
  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetPersistentDescriptor(nsACString& aPersistentDescriptor) {
  return GetNativePath(aPersistentDescriptor);
}

NS_IMETHODIMP
nsLocalFile::SetPersistentDescriptor(const nsACString& aPersistentDescriptor) {
  return InitWithNativePath(aPersistentDescriptor);
}

NS_IMETHODIMP
nsLocalFile::Reveal() {
  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

#ifdef MOZ_WIDGET_GTK
  nsCOMPtr<nsIGIOService> giovfs = do_GetService(NS_GIOSERVICE_CONTRACTID);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_no_giovfs_1(giovfs ? 1 : 0)) {
#else
  if (!giovfs) {
#endif
    return NS_ERROR_FAILURE;
  }
  return giovfs->RevealFile(this);
#elif defined(MOZ_WIDGET_COCOA)
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::RevealFileInFinder(url);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
#else
  return NS_ERROR_FAILURE;
#endif
}

NS_IMETHODIMP
nsLocalFile::Launch() {
  if (!FilePreferences::IsAllowedPath(mPath)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

#ifdef MOZ_WIDGET_GTK
  nsCOMPtr<nsIGIOService> giovfs = do_GetService(NS_GIOSERVICE_CONTRACTID);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_no_giovfs_2(giovfs ? 1 : 0)) {
#else
  if (!giovfs) {
#endif
    return NS_ERROR_FAILURE;
  }

  return giovfs->LaunchFile(mPath);
#elif defined(MOZ_WIDGET_ANDROID)
  // Not supported on GeckoView
  return NS_ERROR_NOT_IMPLEMENTED;
#elif defined(MOZ_WIDGET_COCOA)
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::OpenURL(url);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
#else
  return NS_ERROR_FAILURE;
#endif
}

nsresult NS_NewNativeLocalFile(const nsACString& aPath, nsIFile** aResult) {
  RefPtr<nsLocalFile> file = new nsLocalFile();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_path_nonempty(aPath.IsEmpty() ? 1 : 0)) {
#else
  if (!aPath.IsEmpty()) {
#endif
    nsresult rv = file->InitWithNativePath(aPath);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu4_rv_fail_09(static_cast<uint32_t>(rv))) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }
  }
  file.forget(aResult);
  return NS_OK;
}

nsresult NS_NewUTF8LocalFile(const nsACString& aPath, nsIFile** aResult) {
  static_assert(NS_IsNativeUTF8());
  return NS_NewNativeLocalFile(aPath, aResult);
}

nsresult NS_NewPathStringLocalFile(const PathSubstring& aPath,
                                   nsIFile** aResult) {
  return NS_NewNativeLocalFile(aPath, aResult);
}

//-----------------------------------------------------------------------------
// unicode support
//-----------------------------------------------------------------------------

#define SET_UCS(func, ucsArg)                          \
  {                                                    \
    nsAutoCString buf;                                 \
    nsresult rv = NS_CopyUnicodeToNative(ucsArg, buf); \
    if (NS_FAILED(rv)) return rv;                      \
    return (func)(buf);                                \
  }

#define GET_UCS(func, ucsArg)                   \
  {                                             \
    nsAutoCString buf;                          \
    nsresult rv = (func)(buf);                  \
    if (NS_FAILED(rv)) return rv;               \
    return NS_CopyNativeToUnicode(buf, ucsArg); \
  }

#define SET_UCS_2ARGS_2(func, opaqueArg, ucsArg)       \
  {                                                    \
    nsAutoCString buf;                                 \
    nsresult rv = NS_CopyUnicodeToNative(ucsArg, buf); \
    if (NS_FAILED(rv)) return rv;                      \
    return (func)(opaqueArg, buf);                     \
  }

// Unicode interface Wrapper
nsresult nsLocalFile::InitWithPath(const nsAString& aFilePath) {
  SET_UCS(InitWithNativePath, aFilePath);
}
nsresult nsLocalFile::Append(const nsAString& aNode) {
  SET_UCS(AppendNative, aNode);
}
nsresult nsLocalFile::AppendRelativePath(const nsAString& aNode) {
  SET_UCS(AppendRelativeNativePath, aNode);
}
nsresult nsLocalFile::GetLeafName(nsAString& aLeafName) {
  GET_UCS(GetNativeLeafName, aLeafName);
}
nsresult nsLocalFile::SetLeafName(const nsAString& aLeafName) {
  SET_UCS(SetNativeLeafName, aLeafName);
}
nsresult nsLocalFile::GetPath(nsAString& aResult) {
  return NS_CopyNativeToUnicode(mPath, aResult);
}
nsresult nsLocalFile::CopyTo(nsIFile* aNewParentDir,
                             const nsAString& aNewName) {
  SET_UCS_2ARGS_2(CopyToNative, aNewParentDir, aNewName);
}
nsresult nsLocalFile::CopyToFollowingLinks(nsIFile* aNewParentDir,
                                           const nsAString& aNewName) {
  SET_UCS_2ARGS_2(CopyToFollowingLinksNative, aNewParentDir, aNewName);
}
nsresult nsLocalFile::MoveTo(nsIFile* aNewParentDir,
                             const nsAString& aNewName) {
  SET_UCS_2ARGS_2(MoveToNative, aNewParentDir, aNewName);
}
NS_IMETHODIMP
nsLocalFile::MoveToFollowingLinks(nsIFile* aNewParentDir,
                                  const nsAString& aNewName) {
  SET_UCS_2ARGS_2(MoveToFollowingLinksNative, aNewParentDir, aNewName);
}

NS_IMETHODIMP
nsLocalFile::RenameTo(nsIFile* aNewParentDir, const nsAString& aNewName) {
  SET_UCS_2ARGS_2(RenameToNative, aNewParentDir, aNewName);
}

NS_IMETHODIMP
nsLocalFile::RenameToNative(nsIFile* aNewParentDir,
                            const nsACString& aNewName) {
  nsresult rv;

  // check to make sure that this has been initialized properly
  CHECK_mPath();

  // check to make sure that we have a new parent
  nsAutoCString newPathName;
  rv = GetNativeTargetPathName(aNewParentDir, aNewName, newPathName);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_10(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  if (!FilePreferences::IsAllowedPath(newPathName)) {
    return NS_ERROR_FILE_ACCESS_DENIED;
  }

  // try for atomic rename
  if (rename(mPath.get(), newPathName.get()) < 0) {
    if (errno == EXDEV) {
      rv = NS_ERROR_FILE_ACCESS_DENIED;
    } else {
      rv = NSRESULT_FOR_ERRNO();
    }
  }

  return rv;
}

nsresult nsLocalFile::GetTarget(nsAString& aResult) {
  GET_UCS(GetNativeTarget, aResult);
}

nsresult NS_NewLocalFile(const nsAString& aPath, nsIFile** aResult) {
  nsAutoCString buf;
  nsresult rv = NS_CopyUnicodeToNative(aPath, buf);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_11(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  return NS_NewNativeLocalFile(buf, aResult);
}

// nsILocalFileMac

#ifdef MOZ_WIDGET_COCOA

NS_IMETHODIMP
nsLocalFile::HasXAttr(const nsACString& aAttrName, bool* aHasAttr) {
  NS_ENSURE_ARG_POINTER(aHasAttr);

  nsAutoCString attrName{aAttrName};

  ssize_t size = getxattr(mPath.get(), attrName.get(), nullptr, 0, 0, 0);
  if (size == -1) {
    if (errno == ENOATTR) {
      *aHasAttr = false;
    } else {
      return NSRESULT_FOR_ERRNO();
    }
  } else {
    *aHasAttr = true;
  }

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetXAttr(const nsACString& aAttrName,
                      nsTArray<uint8_t>& aAttrValue) {
  aAttrValue.Clear();

  nsAutoCString attrName{aAttrName};

  ssize_t size = getxattr(mPath.get(), attrName.get(), nullptr, 0, 0, 0);

  if (size == -1) {
    return NSRESULT_FOR_ERRNO();
  }

  for (;;) {
    aAttrValue.SetCapacity(size);

    // The attribute can change between our first call and this call, so we need
    // to re-check the size and possibly call with a larger buffer.
    ssize_t newSize = getxattr(mPath.get(), attrName.get(),
                               aAttrValue.Elements(), size, 0, 0);
    if (newSize == -1) {
      return NSRESULT_FOR_ERRNO();
    }

    if (newSize <= size) {
      aAttrValue.SetLength(newSize);
      break;
    } else {
      size = newSize;
    }
  }

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::SetXAttr(const nsACString& aAttrName,
                      const nsTArray<uint8_t>& aAttrValue) {
  nsAutoCString attrName{aAttrName};

  if (setxattr(mPath.get(), attrName.get(), aAttrValue.Elements(),
               aAttrValue.Length(), 0, 0) == -1) {
    return NSRESULT_FOR_ERRNO();
  }

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::DelXAttr(const nsACString& aAttrName) {
  nsAutoCString attrName{aAttrName};

  // Ignore removing an attribute that does not exist.
  if (removexattr(mPath.get(), attrName.get(), 0) == -1) {
    return NSRESULT_FOR_ERRNO();
  }

  return NS_OK;
}

static nsresult MacErrorMapper(OSErr inErr) {
  nsresult outErr;

  switch (inErr) {
    case noErr:
      outErr = NS_OK;
      break;

    case fnfErr:
    case afpObjectNotFound:
    case afpDirNotFound:
      outErr = NS_ERROR_FILE_NOT_FOUND;
      break;

    case dupFNErr:
    case afpObjectExists:
      outErr = NS_ERROR_FILE_ALREADY_EXISTS;
      break;

    case dskFulErr:
    case afpDiskFull:
      outErr = NS_ERROR_FILE_NO_DEVICE_SPACE;
      break;

    case fLckdErr:
    case afpVolLocked:
      outErr = NS_ERROR_FILE_IS_LOCKED;
      break;

    case afpAccessDenied:
      outErr = NS_ERROR_FILE_ACCESS_DENIED;
      break;

    case afpDirNotEmpty:
      outErr = NS_ERROR_FILE_DIR_NOT_EMPTY;
      break;

    // Can't find good map for some
    case bdNamErr:
      outErr = NS_ERROR_FAILURE;
      break;

    default:
      outErr = NS_ERROR_FAILURE;
      break;
  }

  return outErr;
}

NS_IMETHODIMP
nsLocalFile::InitWithCFURL(CFURLRef aCFURL) {
  UInt8 path[PATH_MAX];
  if (::CFURLGetFileSystemRepresentation(aCFURL, true, path, PATH_MAX)) {
    nsDependentCString nativePath((char*)path);
    return InitWithNativePath(nativePath);
  }

  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::InitWithFSRef(const FSRef* aFSRef) {
  if (NS_WARN_IF(!aFSRef)) {
    return NS_ERROR_INVALID_ARG;
  }

  CFURLRef newURLRef = ::CFURLCreateFromFSRef(kCFAllocatorDefault, aFSRef);
  if (newURLRef) {
    nsresult rv = InitWithCFURL(newURLRef);
    ::CFRelease(newURLRef);
    return rv;
  }

  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::GetCFURL(CFURLRef* aResult) {
  CHECK_mPath();

  bool isDir;
  IsDirectory(&isDir);
  *aResult = ::CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault, (UInt8*)mPath.get(), mPath.Length(), isDir);

  return (*aResult ? NS_OK : NS_ERROR_FAILURE);
}

NS_IMETHODIMP
nsLocalFile::GetFSRef(FSRef* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }

  nsresult rv = NS_ERROR_FAILURE;

  CFURLRef url = nullptr;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    if (::CFURLGetFSRef(url, aResult)) {
      rv = NS_OK;
    }
    ::CFRelease(url);
  }

  return rv;
}

NS_IMETHODIMP
nsLocalFile::GetFileType(OSType* aFileType) {
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::GetFileTypeCode(url, aFileType);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::SetFileType(OSType aFileType) {
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::SetFileTypeCode(url, aFileType);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::GetFileCreator(OSType* aFileCreator) {
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::GetFileCreatorCode(url, aFileCreator);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::SetFileCreator(OSType aFileCreator) {
  CFURLRef url;
  if (NS_SUCCEEDED(GetCFURL(&url))) {
    nsresult rv = CocoaFileUtils::SetFileCreatorCode(url, aFileCreator);
    ::CFRelease(url);
    return rv;
  }
  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsLocalFile::LaunchWithDoc(nsIFile* aDocToLoad, bool aLaunchInBackground) {
  bool isExecutable;
  nsresult rv = IsExecutable(&isExecutable);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_12(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_not_exec(isExecutable ? 1 : 0)) {
#else
  if (!isExecutable) {
#endif
    return NS_ERROR_FILE_EXECUTION_FAILED;
  }

  FSRef appFSRef, docFSRef;
  rv = GetFSRef(&appFSRef);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_13(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  if (aDocToLoad) {
    nsCOMPtr<nsILocalFileMac> macDoc = do_QueryInterface(aDocToLoad);
    rv = macDoc->GetFSRef(&docFSRef);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lfu4_rv_fail_14(static_cast<uint32_t>(rv))) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }
  }

  LSLaunchFlags theLaunchFlags = kLSLaunchDefaults;
  LSLaunchFSRefSpec thelaunchSpec;

  if (aLaunchInBackground) {
    theLaunchFlags |= kLSLaunchDontSwitch;
  }
  memset(&thelaunchSpec, 0, sizeof(LSLaunchFSRefSpec));

  thelaunchSpec.appRef = &appFSRef;
  if (aDocToLoad) {
    thelaunchSpec.numDocs = 1;
    thelaunchSpec.itemRefs = &docFSRef;
  }
  thelaunchSpec.launchFlags = theLaunchFlags;

  OSErr err = ::LSOpenFromRefSpec(&thelaunchSpec, nullptr);
  if (err != noErr) {
    return MacErrorMapper(err);
  }

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::IsPackage(bool* aResult) {
  if (NS_WARN_IF(!aResult)) {
    return NS_ERROR_INVALID_ARG;
  }
  *aResult = false;

  CFURLRef url;
  nsresult rv = GetCFURL(&url);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_15(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  CFBooleanRef isPackage = nullptr;
  Boolean success = ::CFURLCopyResourcePropertyForKey(url, kCFURLIsPackageKey,
                                                      &isPackage, nullptr);

  ::CFRelease(url);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_not_success(success ? 1 : 0)) {
#else
  if (!success) {
#endif
    return NS_ERROR_FAILURE;
  }

  *aResult = ::CFBooleanGetValue(isPackage);
  ::CFRelease(isPackage);

  return NS_OK;
}

NS_IMETHODIMP
nsLocalFile::GetBundleDisplayName(nsAString& aOutBundleName) {
  bool isPackage = false;
  nsresult rv = IsPackage(&isPackage);
  if (NS_FAILED(rv) || !isPackage) {
    return NS_ERROR_FAILURE;
  }

  nsAutoString name;
  rv = GetLeafName(name);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_16(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  constexpr auto kAppSuffix = u".app"_ns;
  if (StringEndsWith(name, kAppSuffix)) {
    aOutBundleName = Substring(name, 0, name.Length() - kAppSuffix.Length());
  } else {
    aOutBundleName = name;
  }

  return NS_OK;
}

nsresult NS_NewLocalFileWithFSRef(const FSRef* aFSRef,
                                  nsILocalFileMac** aResult) {
  RefPtr<nsLocalFile> file = new nsLocalFile();

  nsresult rv = file->InitWithFSRef(aFSRef);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_17(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  file.forget(aResult);
  return NS_OK;
}

nsresult NS_NewLocalFileWithCFURL(const CFURLRef aURL,
                                  nsILocalFileMac** aResult) {
  RefPtr<nsLocalFile> file = new nsLocalFile();

  nsresult rv = file->InitWithCFURL(aURL);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lfu4_rv_fail_18(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  file.forget(aResult);
  return NS_OK;
}

#endif
