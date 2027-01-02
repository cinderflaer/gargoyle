/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsAppFileLocationProvider.h"

#include "nsAppDirectoryServiceDefs.h"
#include "nsAtom.h"
#include "nsCRT.h"
#include "nsDirectoryServiceDefs.h"
#include "nsEnumeratorUtils.h"
#include "nsIDirectoryService.h"
#include "nsIFile.h"
#include "nsSimpleEnumerator.h"
#include "nsString.h"
#include "nsXREDirProvider.h"
#include "prenv.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif
#if defined(MOZ_WIDGET_COCOA)
#  include <Carbon/Carbon.h>

#  include "CocoaFileUtils.h"
#  include "nsILocalFileMac.h"
#elif defined(XP_WIN)
#  include <shlobj.h>
#  include <windows.h>
#elif defined(XP_UNIX)
#  include <sys/param.h>
#  include <unistd.h>
#endif

// WARNING: These hard coded names need to go away. They need to
// come from localizable resources

#if defined(MOZ_WIDGET_COCOA)
#  define APP_REGISTRY_NAME "Application Registry"_ns
#  define ESSENTIAL_FILES "Essential Files"_ns
#elif defined(XP_WIN)
#  define APP_REGISTRY_NAME "registry.dat"_ns
#else
#  define APP_REGISTRY_NAME "appreg"_ns
#endif

// define default product directory
#define DEFAULT_PRODUCT_DIR nsLiteralCString(MOZ_USER_DIR)

#define DEFAULTS_DIR_NAME "defaults"_ns
#define DEFAULTS_PREF_DIR_NAME "pref"_ns
#define RES_DIR_NAME "res"_ns
#define CHROME_DIR_NAME "chrome"_ns

//*****************************************************************************
// nsAppFileLocationProvider::Constructor/Destructor
//*****************************************************************************

nsAppFileLocationProvider::nsAppFileLocationProvider() = default;

//*****************************************************************************
// nsAppFileLocationProvider::nsISupports
//*****************************************************************************

NS_IMPL_ISUPPORTS(nsAppFileLocationProvider, nsIDirectoryServiceProvider)

//*****************************************************************************
// nsAppFileLocationProvider::nsIDirectoryServiceProvider
//*****************************************************************************

NS_IMETHODIMP
nsAppFileLocationProvider::GetFile(const char* aProp, bool* aPersistent,
                                   nsIFile** aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_appdir_has_prop(aProp ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!aProp)) {
#endif
    return NS_ERROR_INVALID_ARG;
  }

  nsCOMPtr<nsIFile> localFile;
  nsresult rv = NS_ERROR_FAILURE;

  *aResult = nullptr;
  *aPersistent = true;

#ifdef MOZ_FIREBLOOD_GECKO
  const uint8_t propId = fb_xpcom_appdir_prop_id(
      reinterpret_cast<const uint8_t*>(aProp),
      static_cast<uint64_t>(strlen(aProp)));
  if (fb_xpcom_appdir_is_valid_id(propId) != 0u) {
  switch (propId) {
    case 1:
      rv = GetProductDirectory(getter_AddRefs(localFile));
      break;
    case 2:
      rv = GetProductDirectory(getter_AddRefs(localFile));
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendNative(APP_REGISTRY_NAME);
      }
      break;
    case 3:
      rv = CloneMozBinDirectory(getter_AddRefs(localFile));
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendRelativeNativePath(DEFAULTS_DIR_NAME);
      }
      break;
    case 4:
      rv = CloneMozBinDirectory(getter_AddRefs(localFile));
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendRelativeNativePath(DEFAULTS_DIR_NAME);
        if (NS_SUCCEEDED(rv)) {
          rv = localFile->AppendRelativeNativePath(DEFAULTS_PREF_DIR_NAME);
        }
      }
      break;
    case 5:
      rv = GetDefaultUserProfileRoot(getter_AddRefs(localFile));
      break;
    case 6:
      rv = GetDefaultUserProfileRoot(getter_AddRefs(localFile), true);
      break;
    case 7:
      rv = CloneMozBinDirectory(getter_AddRefs(localFile));
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendRelativeNativePath(RES_DIR_NAME);
      }
      break;
    case 8:
      rv = CloneMozBinDirectory(getter_AddRefs(localFile));
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendRelativeNativePath(CHROME_DIR_NAME);
      }
      break;
    case 9:
      rv = CloneMozBinDirectory(getter_AddRefs(localFile));
      break;
    default:
      break;
  }
  }
#else
  if (nsCRT::strcmp(aProp, NS_APP_APPLICATION_REGISTRY_DIR) == 0) {
    rv = GetProductDirectory(getter_AddRefs(localFile));
  } else if (nsCRT::strcmp(aProp, NS_APP_APPLICATION_REGISTRY_FILE) == 0) {
    rv = GetProductDirectory(getter_AddRefs(localFile));
    if (NS_SUCCEEDED(rv)) {
      rv = localFile->AppendNative(APP_REGISTRY_NAME);
    }
  } else if (nsCRT::strcmp(aProp, NS_APP_DEFAULTS_50_DIR) == 0) {
    rv = CloneMozBinDirectory(getter_AddRefs(localFile));
    if (NS_SUCCEEDED(rv)) {
      rv = localFile->AppendRelativeNativePath(DEFAULTS_DIR_NAME);
    }
  } else if (nsCRT::strcmp(aProp, NS_APP_PREF_DEFAULTS_50_DIR) == 0) {
    rv = CloneMozBinDirectory(getter_AddRefs(localFile));
    if (NS_SUCCEEDED(rv)) {
      rv = localFile->AppendRelativeNativePath(DEFAULTS_DIR_NAME);
      if (NS_SUCCEEDED(rv)) {
        rv = localFile->AppendRelativeNativePath(DEFAULTS_PREF_DIR_NAME);
      }
    }
  } else if (nsCRT::strcmp(aProp, NS_APP_USER_PROFILES_ROOT_DIR) == 0) {
    rv = GetDefaultUserProfileRoot(getter_AddRefs(localFile));
  } else if (nsCRT::strcmp(aProp, NS_APP_USER_PROFILES_LOCAL_ROOT_DIR) == 0) {
    rv = GetDefaultUserProfileRoot(getter_AddRefs(localFile), true);
  } else if (nsCRT::strcmp(aProp, NS_APP_RES_DIR) == 0) {
    rv = CloneMozBinDirectory(getter_AddRefs(localFile));
    if (NS_SUCCEEDED(rv)) {
      rv = localFile->AppendRelativeNativePath(RES_DIR_NAME);
    }
  } else if (nsCRT::strcmp(aProp, NS_APP_CHROME_DIR) == 0) {
    rv = CloneMozBinDirectory(getter_AddRefs(localFile));
    if (NS_SUCCEEDED(rv)) {
      rv = localFile->AppendRelativeNativePath(CHROME_DIR_NAME);
    }
  } else if (nsCRT::strcmp(aProp, NS_APP_INSTALL_CLEANUP_DIR) == 0) {
    // This is cloned so that embeddors will have a hook to override
    // with their own cleanup dir.  See bugzilla bug #105087
    rv = CloneMozBinDirectory(getter_AddRefs(localFile));
  }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_appdir_has_result(localFile ? 1u : 0u,
                                 NS_SUCCEEDED(rv) ? 1u : 0u) != 0u) {
#else
  if (localFile && NS_SUCCEEDED(rv)) {
#endif
    localFile.forget(aResult);
    return NS_OK;
  }

  return rv;
}

nsresult nsAppFileLocationProvider::CloneMozBinDirectory(nsIFile** aLocalFile) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_aflp_has_out(aLocalFile ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!aLocalFile)) {
#endif
    return NS_ERROR_INVALID_ARG;
  }
  nsresult rv;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_appdir_has_bin_dir(mMozBinDirectory ? 1u : 0u) == 0u) {
#else
  if (!mMozBinDirectory) {
#endif
    // Get the mozilla bin directory
    // 1. Check the directory service first for NS_XPCOM_CURRENT_PROCESS_DIR
    //    This will be set if a directory was passed to NS_InitXPCOM
    // 2. If that doesn't work, set it to be the current process directory
    nsCOMPtr<nsIProperties> directoryService(
        do_GetService(NS_DIRECTORY_SERVICE_CONTRACTID, &rv));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_aflp_has_dir_svc_ok(NS_SUCCEEDED(rv) ? 1u : 0u) == 0u) {
#else
    if (NS_FAILED(rv)) {
#endif
      return rv;
    }

    rv =
        directoryService->Get(NS_XPCOM_CURRENT_PROCESS_DIR, NS_GET_IID(nsIFile),
                              getter_AddRefs(mMozBinDirectory));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_aflp2_bin_xpcom_fail(static_cast<uint32_t>(rv)) != 0) {
      rv = directoryService->Get(NS_OS_CURRENT_PROCESS_DIR, NS_GET_IID(nsIFile),
                                 getter_AddRefs(mMozBinDirectory));
      if (fb_xpcom_aflp2_bin_os_fail(static_cast<uint32_t>(rv)) != 0) {
        return rv;
      }
    }
  }

  nsCOMPtr<nsIFile> aFile;
  rv = mMozBinDirectory->Clone(getter_AddRefs(aFile));
  if (fb_xpcom_aflp2_bin_clone_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
    if (NS_FAILED(rv)) {
      rv = directoryService->Get(NS_OS_CURRENT_PROCESS_DIR, NS_GET_IID(nsIFile),
                                 getter_AddRefs(mMozBinDirectory));
      if (NS_FAILED(rv)) {
        return rv;
      }
    }
  }

  nsCOMPtr<nsIFile> aFile;
  rv = mMozBinDirectory->Clone(getter_AddRefs(aFile));
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  NS_IF_ADDREF(*aLocalFile = aFile);
  return NS_OK;
}

//----------------------------------------------------------------------------------------
// GetProductDirectory - Gets the directory which contains the application data
// folder
//
// UNIX   : ~/.mozilla/ or ${XDG_CONFIG_HOME:-~/.config}/mozilla
//          if env var MOZ_LEGACY_HOME is set to 1, then ~/.mozilla/ is used
// WIN    : <Application Data folder on user's machine>\Mozilla
// Mac    : :Documents:Mozilla:
//----------------------------------------------------------------------------------------
nsresult nsAppFileLocationProvider::GetProductDirectory(nsIFile** aLocalFile,
                                                        bool aLocal) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_aflp_prod_has_out(aLocalFile ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!aLocalFile)) {
#endif
    return NS_ERROR_INVALID_ARG;
  }

  nsresult rv;
  bool exists;
  nsCOMPtr<nsIFile> localDir;

#if defined(MOZ_WIDGET_COCOA)
  nsCOMPtr<nsILocalFileMac> localDirMac;
  rv = NS_NewLocalFileWithCFURL(
      CocoaFileUtils::GetProductDirectory(aLocal).get(),
      getter_AddRefs(localDirMac));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_1(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  localDir = localDirMac.forget();
#elif defined(XP_WIN)
  nsCOMPtr<nsIProperties> directoryService =
      do_GetService(NS_DIRECTORY_SERVICE_CONTRACTID, &rv);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_2(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  const char* prop = aLocal ? NS_WIN_LOCAL_APPDATA_DIR : NS_WIN_APPDATA_DIR;
  rv = directoryService->Get(prop, NS_GET_IID(nsIFile),
                             getter_AddRefs(localDir));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_3(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#elif defined(XP_UNIX)
  const char* homeDir = PR_GetEnv("HOME");
  rv = NS_NewNativeLocalFile(nsDependentCString(homeDir),
                             getter_AddRefs(localDir));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp2_prod_new_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

#  if defined(MOZ_WIDGET_GTK)
  rv = nsXREDirProvider::GetLegacyOrXDGHomePath(homeDir,
                                                getter_AddRefs(localDir));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_4(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#  endif

#else
#  error dont_know_how_to_get_product_dir_on_your_platform
#endif

#if defined(MOZ_WIDGET_GTK)
  bool legacyExists = nsXREDirProvider::LegacyHomeExists(nullptr);
  if (legacyExists || nsXREDirProvider::IsForceLegacyHome()) {
    nsAutoCString productDir;
    nsAutoCString mozUserDir;
    mozUserDir = nsLiteralCString(MOZ_USER_DIR);
#  ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_aflp_is_dot_char(static_cast<uint8_t>(mozUserDir.get()[0])) ==
        0u) {
#  else
    if (mozUserDir.get()[0] != '.') {
#  endif
      productDir = "."_ns + DEFAULT_PRODUCT_DIR;
    } else {
      productDir = DEFAULT_PRODUCT_DIR;
    }
    rv = localDir->AppendNative(productDir);
  } else {
    rv = localDir->AppendNative(DEFAULT_PRODUCT_DIR);
  }
#else
  rv = localDir->AppendNative(DEFAULT_PRODUCT_DIR);
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp2_prod_app_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  rv = localDir->Exists(&exists);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp_need_create_dir(NS_SUCCEEDED(rv) ? 1u : 0u,
                                    exists ? 1u : 0u) != 0u) {
#else
  if (NS_SUCCEEDED(rv) && !exists) {
#endif
    rv = localDir->Create(nsIFile::DIRECTORY_TYPE, 0700);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp2_prod_cr_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  localDir.forget(aLocalFile);

  return rv;
}

//----------------------------------------------------------------------------------------
// GetDefaultUserProfileRoot - Gets the directory which contains each user
// profile dir
//
// UNIX   : ~/.mozilla/ or ${XDG_CONFIG_HOME:-~/.config}/mozilla
//          if env var MOZ_LEGACY_HOME is set to 1, then ~/.mozilla/ is used
// WIN    : <Application Data folder on user's machine>\Mozilla\Profiles
// Mac    : :Documents:Mozilla:Profiles:
//----------------------------------------------------------------------------------------
nsresult nsAppFileLocationProvider::GetDefaultUserProfileRoot(
    nsIFile** aLocalFile, bool aLocal) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_aflp_root_has_out(aLocalFile ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!aLocalFile)) {
#endif
    return NS_ERROR_INVALID_ARG;
  }

  nsresult rv;
  nsCOMPtr<nsIFile> localDir;

  rv = GetProductDirectory(getter_AddRefs(localDir), aLocal);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp2_prof_get_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

#if defined(MOZ_WIDGET_COCOA) || defined(XP_WIN)
  // These 3 platforms share this part of the path - do them as one
  rv = localDir->AppendRelativeNativePath("Profiles"_ns);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_5(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  bool exists;
  rv = localDir->Exists(&exists);
  if (NS_SUCCEEDED(rv) && !exists) {
    rv = localDir->Create(nsIFile::DIRECTORY_TYPE, 0775);
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_aflp3_rv_fail_6(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#endif

  localDir.forget(aLocalFile);

  return rv;
}

//*****************************************************************************
// nsAppFileLocationProvider::nsIDirectoryServiceProvider
//*****************************************************************************

class nsAppDirectoryEnumerator : public nsSimpleEnumerator {
 public:
  /**
   * aKeyList is a null-terminated list of properties which are provided by
   * aProvider They do not need to be publicly defined keys.
   */
  nsAppDirectoryEnumerator(nsIDirectoryServiceProvider* aProvider,
                           const char* aKeyList[])
      : mProvider(aProvider), mCurrentKey(aKeyList) {}

  const nsID& DefaultInterface() override { return NS_GET_IID(nsIFile); }

  NS_IMETHOD HasMoreElements(bool* aResult) override {
#ifdef MOZ_FIREBLOOD_GECKO
    while (fb_xpcom_aflp_enum_loop_cont(mNext ? 1u : 0u,
                                        *mCurrentKey ? 1u : 0u) != 0u) {
#else
    while (!mNext && *mCurrentKey) {
#endif
      bool dontCare;
      nsCOMPtr<nsIFile> testFile;
      (void)mProvider->GetFile(*mCurrentKey++, &dontCare,
                               getter_AddRefs(testFile));
      mNext = testFile;
    }
#ifdef MOZ_FIREBLOOD_GECKO
    *aResult = fb_xpcom_aflp_has_next_elem(mNext ? 1u : 0u) != 0u;
#else
    *aResult = mNext != nullptr;
#endif
    return NS_OK;
  }

  NS_IMETHOD GetNext(nsISupports** aResult) override {
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_aflp_getnext_has_out(aResult ? 1u : 0u) == 0u)) {
#else
    if (NS_WARN_IF(!aResult)) {
#endif
      return NS_ERROR_INVALID_ARG;
    }
    *aResult = nullptr;

    bool hasMore;
    HasMoreElements(&hasMore);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_aflp_getnext_has_more(hasMore ? 1u : 0u) == 0u) {
#else
    if (!hasMore) {
#endif
      return NS_ERROR_FAILURE;
    }

    *aResult = mNext;
    NS_IF_ADDREF(*aResult);
    mNext = nullptr;

    return *aResult ? NS_OK : NS_ERROR_FAILURE;
  }

 protected:
  nsCOMPtr<nsIDirectoryServiceProvider> mProvider;
  const char** mCurrentKey;
  nsCOMPtr<nsIFile> mNext;
};
