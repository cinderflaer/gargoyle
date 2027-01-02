/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsScriptableInputStream.h"

#include "nsString.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

NS_IMPL_ISUPPORTS(nsScriptableInputStream, nsIScriptableInputStream)

// nsIScriptableInputStream methods
NS_IMETHODIMP
nsScriptableInputStream::Close() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis4_no_in_1(mInputStream ? 1 : 0)) {
#else
  if (!mInputStream) {
#endif
    return NS_ERROR_NOT_INITIALIZED;
  }
  return mInputStream->Close();
}

NS_IMETHODIMP
nsScriptableInputStream::Init(nsIInputStream* aInputStream) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis4_no_ain(aInputStream ? 1 : 0)) {
#else
  if (!aInputStream) {
#endif
    return NS_ERROR_NULL_POINTER;
  }
  mInputStream = aInputStream;
  return NS_OK;
}

NS_IMETHODIMP
nsScriptableInputStream::Available(uint64_t* aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis4_no_in_2(mInputStream ? 1 : 0)) {
#else
  if (!mInputStream) {
#endif
    return NS_ERROR_NOT_INITIALIZED;
  }
  return mInputStream->Available(aResult);
}

NS_IMETHODIMP
nsScriptableInputStream::Read(uint32_t aCount, char** aResult) {
  nsresult rv = NS_OK;
  uint64_t count64 = 0;
  char* buffer = nullptr;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis4_no_in_3(mInputStream ? 1 : 0)) {
#else
  if (!mInputStream) {
#endif
    return NS_ERROR_NOT_INITIALIZED;
  }

  rv = mInputStream->Available(&count64);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis3_read_avail_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif

  // bug716556 - Ensure count+1 doesn't overflow
#ifdef MOZ_FIREBLOOD_GECKO
  uint32_t count = fb_xpcom_scriptable_read_count(count64, aCount);
#else
  uint32_t count =
      XPCOM_MIN((uint32_t)XPCOM_MIN<uint64_t>(count64, aCount), UINT32_MAX - 1);
#endif
  buffer = (char*)malloc(count + 1);  // make room for '\0'
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis3_read_no_buf(buffer ? 1 : 0) != 0) {
    return NS_ERROR_OUT_OF_MEMORY;
  }

  rv = ReadHelper(buffer, count);
  if (fb_xpcom_sis3_read_hlp_fail(static_cast<uint32_t>(rv)) != 0) {
    free(buffer);
    return rv;
  }
#else
  if (!buffer) {
    return NS_ERROR_OUT_OF_MEMORY;
  }

  rv = ReadHelper(buffer, count);
  if (NS_FAILED(rv)) {
    free(buffer);
    return rv;
  }
#endif

  buffer[count] = '\0';
  *aResult = buffer;
  return NS_OK;
}

NS_IMETHODIMP
nsScriptableInputStream::ReadBytes(uint32_t aCount, nsACString& aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis3_rbytes_no_in(mInputStream ? 1 : 0) != 0) {
    return NS_ERROR_NOT_INITIALIZED;
  }
#else
  if (!mInputStream) {
    return NS_ERROR_NOT_INITIALIZED;
  }
#endif

  if (!aResult.SetLength(aCount, mozilla::fallible)) {
    return NS_ERROR_OUT_OF_MEMORY;
  }

  MOZ_ASSERT(aResult.Length() == aCount);
  char* ptr = aResult.BeginWriting();
  nsresult rv = ReadHelper(ptr, aCount);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_sis3_rbytes_hlp_fail(static_cast<uint32_t>(rv)) != 0) {
    aResult.Truncate();
  }
#else
  if (NS_FAILED(rv)) {
    aResult.Truncate();
  }
#endif
  return rv;
}

nsresult nsScriptableInputStream::ReadHelper(char* aBuffer, uint32_t aCount) {
  uint32_t totalBytesRead = 0;
  while (true) {
    uint32_t bytesRead;
    nsresult rv = mInputStream->Read(aBuffer + totalBytesRead,
                                     aCount - totalBytesRead, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_sis3_hlp_read_fail(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }

    totalBytesRead += bytesRead;
    if (fb_xpcom_sis3_hlp_done(totalBytesRead, aCount) != 0) {
#else
    if (NS_FAILED(rv)) {
      return rv;
    }

    totalBytesRead += bytesRead;
    if (totalBytesRead == aCount) {
#endif
      break;
    }

    // If we have read zero bytes, we have hit EOF.
    if (bytesRead == 0) {
      return NS_ERROR_FAILURE;
    }
  }
  return NS_OK;
}

nsresult nsScriptableInputStream::Create(REFNSIID aIID, void** aResult) {
  RefPtr sis = mozilla::MakeRefPtr<nsScriptableInputStream>();
  return sis->QueryInterface(aIID, aResult);
}
