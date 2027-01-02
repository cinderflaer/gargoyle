/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsLinebreakConverter.h"

#include "nsCRT.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include <type_traits>
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

/*----------------------------------------------------------------------------
  GetLinebreakString

  Could make this inline
----------------------------------------------------------------------------*/
static const char* GetLinebreakString(
    nsLinebreakConverter::ELinebreakType aBreakType) {
  static const char* const sLinebreaks[] = {"",            // any
                                            NS_LINEBREAK,  // platform
                                            LFSTR,         // content
                                            CRLF,          // net
                                            CRSTR,         // Mac
                                            LFSTR,         // Unix
                                            CRLF,          // Windows
                                            " ",           // space
                                            nullptr};

  return sLinebreaks[aBreakType];
}

/*----------------------------------------------------------------------------
  AppendLinebreak

  Wee inline method to append a line break. Modifies ioDest.
----------------------------------------------------------------------------*/
template <class T>
void AppendLinebreak(T*& aIoDest, const char* aLineBreakStr) {
  *aIoDest++ = *aLineBreakStr;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb_has_second_char(static_cast<uint8_t>(aLineBreakStr[1])) != 0u) {
#else
  if (aLineBreakStr[1]) {
#endif
    *aIoDest++ = aLineBreakStr[1];
  }
}

/*----------------------------------------------------------------------------
  CountChars

  Counts occurrences of breakStr in aSrc
----------------------------------------------------------------------------*/
template <class T>
int32_t CountLinebreaks(const T* aSrc, int32_t aInLen, const char* aBreakStr) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb_valid_break_ptr(aBreakStr ? 1u : 0u,
                                  aBreakStr ? static_cast<uint8_t>(aBreakStr[0]) : 0u,
                                  aInLen) != 0u) {
    uint64_t fbCount = 0;
    int32_t fbRc = -1;
    if constexpr (std::is_same_v<T, char>) {
      fbRc = fb_str_count_linebreaks(
          reinterpret_cast<const uint8_t*>(aSrc), static_cast<uint64_t>(aInLen),
          static_cast<uint8_t>(aBreakStr[0]),
          static_cast<uint8_t>(aBreakStr[1]), &fbCount);
    } else if constexpr (std::is_same_v<T, char16_t>) {
      fbRc = fb_str_count_linebreaks_u16(
          reinterpret_cast<const uint16_t*>(aSrc),
          static_cast<uint64_t>(aInLen), static_cast<uint8_t>(aBreakStr[0]),
          static_cast<uint8_t>(aBreakStr[1]), &fbCount);
    }
    if (fbRc == 0) {
      return static_cast<int32_t>(fbCount);
    }
  }
#endif
  const T* src = aSrc;
  const T* srcEnd = aSrc + aInLen;
  int32_t theCount = 0;

#ifdef MOZ_FIREBLOOD_GECKO
  while (src < srcEnd) {
    if (fb_xpcom_lb_is_same_char_u16(static_cast<uint16_t>(*src),
                                     static_cast<uint16_t>(*aBreakStr)) != 0u) {
      src++;

      if (aBreakStr[1]) {
        if (src < srcEnd &&
            fb_xpcom_lb_is_pair_match_u16(static_cast<uint16_t>(aBreakStr[0]),
                                          static_cast<uint16_t>(*src),
                                          static_cast<uint8_t>(aBreakStr[0]),
                                          static_cast<uint8_t>(aBreakStr[1])) != 0u) {
          src++;
          theCount++;
        }
      } else {
        theCount++;
      }
    } else {
      src++;
    }
  }
#else
  while (src < srcEnd) {
    if (*src == *aBreakStr) {
      src++;

      if (aBreakStr[1]) {
        if (src < srcEnd && *src == aBreakStr[1]) {
          src++;
          theCount++;
        }
      } else {
        theCount++;
      }
    } else {
      src++;
    }
  }
#endif

  return theCount;
}

/*----------------------------------------------------------------------------
  ConvertBreaks

  ioLen *includes* a terminating null, if any
----------------------------------------------------------------------------*/
template <class T>
static T* ConvertBreaks(const T* aInSrc, int32_t& aIoLen, const char* aSrcBreak,
                        const char* aDestBreak) {
  NS_ASSERTION(aInSrc && aSrcBreak && aDestBreak, "Got a null string");

  T* resultString = nullptr;

  // handle the no conversion case
  if (nsCRT::strcmp(aSrcBreak, aDestBreak) == 0) {
    resultString = (T*)malloc(sizeof(T) * aIoLen);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lbc2_no_res_1(resultString ? 1 : 0)) {
#else
    if (!resultString) {
#endif
      return nullptr;
    }
    memcpy(resultString, aInSrc,
           sizeof(T) * aIoLen);  // includes the null, if any
    return resultString;
  }

  int32_t srcBreakLen = strlen(aSrcBreak);
  int32_t destBreakLen = strlen(aDestBreak);

  // handle the easy case, where the string length does not change, and the
  // breaks are only 1 char long, i.e. CR <-> LF
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_linebreak_is_simple_copy(srcBreakLen, destBreakLen) != 0) {
#else
  if (srcBreakLen == destBreakLen && srcBreakLen == 1) {
#endif
    resultString = (T*)malloc(sizeof(T) * aIoLen);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lbc2_no_res_2(resultString ? 1 : 0)) {
#else
    if (!resultString) {
#endif
      return nullptr;
    }

    const T* src = aInSrc;
    const T* srcEnd = aInSrc + aIoLen;  // includes null, if any
    T* dst = resultString;

    char srcBreakChar = *aSrcBreak;  // we know it's one char long already
    char dstBreakChar = *aDestBreak;

    while (src < srcEnd) {
      if (*src == srcBreakChar) {
        *dst++ = dstBreakChar;
        src++;
      } else {
        *dst++ = *src++;
      }
    }

    // aIoLen does not change
  } else {
    // src and dest termination is different length. Do it a slower way.

    // count linebreaks in src. Assumes that chars in 2-char linebreaks are
    // unique.
    int32_t numLinebreaks = CountLinebreaks(aInSrc, aIoLen, aSrcBreak);

#ifdef MOZ_FIREBLOOD_GECKO
    int32_t newBufLen = fb_xpcom_linebreak_new_len(
        aIoLen, numLinebreaks, srcBreakLen, destBreakLen);
#else
    int32_t newBufLen =
        aIoLen - (numLinebreaks * srcBreakLen) + (numLinebreaks * destBreakLen);
#endif
    resultString = (T*)malloc(sizeof(T) * newBufLen);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lbc2_no_res_3(resultString ? 1 : 0)) {
#else
    if (!resultString) {
#endif
      return nullptr;
    }

    const T* src = aInSrc;
    const T* srcEnd = aInSrc + aIoLen;  // includes null, if any
    T* dst = resultString;

    while (src < srcEnd) {
      if (*src == *aSrcBreak) {
        *dst++ = *aDestBreak;
        if (aDestBreak[1]) {
          *dst++ = aDestBreak[1];
        }

        src++;
        if (src < srcEnd && aSrcBreak[1] && *src == aSrcBreak[1]) {
          src++;
        }
      } else {
        *dst++ = *src++;
      }
    }

    aIoLen = newBufLen;
  }

  return resultString;
}

/*----------------------------------------------------------------------------
  ConvertBreaksInSitu

  Convert breaks in situ. Can only do this if the linebreak length
  does not change.
----------------------------------------------------------------------------*/
template <class T>
static void ConvertBreaksInSitu(T* aInSrc, int32_t aInLen, char aSrcBreak,
                                char aDestBreak) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (aInSrc && aInLen >= 0) {
    if constexpr (std::is_same_v<T, char>) {
      if (fb_str_convert_breaks_inplace_u8(
              reinterpret_cast<uint8_t*>(aInSrc), static_cast<uint64_t>(aInLen),
              static_cast<uint8_t>(aSrcBreak),
              static_cast<uint8_t>(aDestBreak)) == 0) {
        return;
      }
    } else if constexpr (std::is_same_v<T, char16_t>) {
      if (fb_str_convert_breaks_inplace_u16(
              reinterpret_cast<uint16_t*>(aInSrc),
              static_cast<uint64_t>(aInLen), static_cast<uint8_t>(aSrcBreak),
              static_cast<uint8_t>(aDestBreak)) == 0) {
        return;
      }
    }
  }
#endif
  T* src = aInSrc;
  T* srcEnd = aInSrc + aInLen;

  while (src < srcEnd) {
    if (*src == aSrcBreak) {
      *src = aDestBreak;
    }

    src++;
  }
}

/*----------------------------------------------------------------------------
  ConvertUnknownBreaks

  Convert unknown line breaks to the specified break.

  This will convert CRLF pairs to one break, and single CR or LF to a break.
----------------------------------------------------------------------------*/
template <class T>
static T* ConvertUnknownBreaks(const T* aInSrc, int32_t& aIoLen,
                               const char* aDestBreak) {
  const T* src = aInSrc;
  const T* srcEnd = aInSrc + aIoLen;  // includes null, if any

  int32_t destBreakLen = strlen(aDestBreak);
  int32_t finalLen = 0;

#ifdef MOZ_FIREBLOOD_GECKO
  if (aInSrc && aIoLen >= 0 && destBreakLen <= 2) {
    uint64_t fbFinal = 0;
    int32_t fbLenRc = -1;
    if constexpr (std::is_same_v<T, char>) {
      fbLenRc = fb_str_convert_breaks_len_u8(
          reinterpret_cast<const uint8_t*>(aInSrc),
          static_cast<uint64_t>(aIoLen), static_cast<uint64_t>(destBreakLen),
          &fbFinal);
    } else if constexpr (std::is_same_v<T, char16_t>) {
      fbLenRc = fb_str_convert_breaks_len_u16(
          reinterpret_cast<const uint16_t*>(aInSrc),
          static_cast<uint64_t>(aIoLen), static_cast<uint64_t>(destBreakLen),
          &fbFinal);
    }
    if (fbLenRc == 0 && fbFinal <= static_cast<uint64_t>(INT32_MAX)) {
      finalLen = static_cast<int32_t>(fbFinal);
      T* fbOut = (T*)malloc(sizeof(T) * finalLen);
      if (!fbOut) {
        return nullptr;
      }
      uint64_t fbWritten = 0;
      const uint8_t d0 = static_cast<uint8_t>(aDestBreak[0]);
      const uint8_t d1 = destBreakLen == 2 ? static_cast<uint8_t>(aDestBreak[1]) : 0;
      int32_t fbWriteRc = -1;
      if constexpr (std::is_same_v<T, char>) {
        fbWriteRc = fb_str_convert_unknown_breaks_u8(
            reinterpret_cast<const uint8_t*>(aInSrc),
            static_cast<uint64_t>(aIoLen), reinterpret_cast<uint8_t*>(fbOut),
            static_cast<uint64_t>(finalLen), d0, d1, &fbWritten);
      } else if constexpr (std::is_same_v<T, char16_t>) {
        fbWriteRc = fb_str_convert_unknown_breaks_u16(
            reinterpret_cast<const uint16_t*>(aInSrc),
            static_cast<uint64_t>(aIoLen), reinterpret_cast<uint16_t*>(fbOut),
            static_cast<uint64_t>(finalLen), d0, d1, &fbWritten);
      }
      if (fbWriteRc == 0 && fbWritten == fbFinal) {
        aIoLen = finalLen;
        return fbOut;
      }
      free(fbOut);
    }
  }
#endif

  while (src < srcEnd) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lb2_is_cr(static_cast<uint16_t>(*src),
                           static_cast<uint16_t>(nsCRT::CR)) != 0u) {
      if (fb_xpcom_lb2_is_crlf_pair((src + 1 < srcEnd) ? 1u : 0u,
                                    (src + 1 < srcEnd) ? static_cast<uint16_t>(src[1]) : 0u,
                                    static_cast<uint16_t>(nsCRT::LF)) != 0u) {
        // CRLF
        finalLen += destBreakLen;
        src++;
      } else {
        // Lone CR
        finalLen += destBreakLen;
      }
    } else if (fb_xpcom_lb2_is_lf(static_cast<uint16_t>(*src),
                                  static_cast<uint16_t>(nsCRT::LF)) != 0u) {
#else
    if (*src == nsCRT::CR) {
      if (src + 1 < srcEnd && src[1] == nsCRT::LF) {
        // CRLF
        finalLen += destBreakLen;
        src++;
      } else {
        // Lone CR
        finalLen += destBreakLen;
      }
    } else if (*src == nsCRT::LF) {
#endif
      // Lone LF
      finalLen += destBreakLen;
    } else {
      finalLen++;
    }
    src++;
  }

  T* resultString = (T*)malloc(sizeof(T) * finalLen);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lbc2_no_res_4(resultString ? 1 : 0)) {
#else
  if (!resultString) {
#endif
    return nullptr;
  }

  src = aInSrc;
  srcEnd = aInSrc + aIoLen;  // includes null, if any

  T* dst = resultString;

  while (src < srcEnd) {
    if (*src == nsCRT::CR) {
      if (src + 1 < srcEnd && src[1] == nsCRT::LF) {
        // CRLF
        AppendLinebreak(dst, aDestBreak);
        src++;
      } else {
        // Lone CR
        AppendLinebreak(dst, aDestBreak);
      }
    } else if (*src == nsCRT::LF) {
      // Lone LF
      AppendLinebreak(dst, aDestBreak);
    } else {
      *dst++ = *src;
    }
    src++;
  }

  aIoLen = finalLen;
  return resultString;
}

/*----------------------------------------------------------------------------
  ConvertLineBreaks

----------------------------------------------------------------------------*/
char* nsLinebreakConverter::ConvertLineBreaks(const char* aSrc,
                                              ELinebreakType aSrcBreaks,
                                              ELinebreakType aDestBreaks,
                                              int32_t aSrcLen,
                                              int32_t* aOutLen) {
  NS_ASSERTION(aDestBreaks != eLinebreakAny && aSrcBreaks != eLinebreakSpace,
               "Invalid parameter");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_has_src(aSrc ? 1u : 0u) == 0u) {
#else
  if (!aSrc) {
#endif
    return nullptr;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  int32_t sourceLen =
      (fb_xpcom_lb2_is_ignore_len(aSrcLen, kIgnoreLen) != 0u) ? strlen(aSrc) + 1
                                                              : aSrcLen;
#else
  int32_t sourceLen = (aSrcLen == kIgnoreLen) ? strlen(aSrc) + 1 : aSrcLen;
#endif

  char* resultString;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_is_any_break(static_cast<int32_t>(aSrcBreaks),
                                static_cast<int32_t>(eLinebreakAny)) != 0u) {
#else
  if (aSrcBreaks == eLinebreakAny) {
#endif
    resultString =
        ConvertUnknownBreaks(aSrc, sourceLen, GetLinebreakString(aDestBreaks));
  } else
    resultString =
        ConvertBreaks(aSrc, sourceLen, GetLinebreakString(aSrcBreaks),
                      GetLinebreakString(aDestBreaks));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_has_out_len(aOutLen ? 1u : 0u) != 0u) {
#else
  if (aOutLen) {
#endif
    *aOutLen = sourceLen;
  }
  return resultString;
}

/*----------------------------------------------------------------------------
  ConvertLineBreaksInSitu

----------------------------------------------------------------------------*/
nsresult nsLinebreakConverter::ConvertLineBreaksInSitu(
    char** aIoBuffer, ELinebreakType aSrcBreaks, ELinebreakType aDestBreaks,
    int32_t aSrcLen, int32_t* aOutLen) {
  NS_ASSERTION(aIoBuffer && *aIoBuffer, "Null pointer passed");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_is_null_io(aIoBuffer ? 1u : 0u,
                              (aIoBuffer && *aIoBuffer) ? 1u : 0u) != 0u) {
#else
  if (!aIoBuffer || !*aIoBuffer) {
#endif
    return NS_ERROR_NULL_POINTER;
  }

  NS_ASSERTION(aDestBreaks != eLinebreakAny && aSrcBreaks != eLinebreakSpace,
               "Invalid parameter");

  int32_t sourceLen =
      (aSrcLen == kIgnoreLen) ? strlen(*aIoBuffer) + 1 : aSrcLen;

  // can we convert in-place?
  const char* srcBreaks = GetLinebreakString(aSrcBreaks);
  const char* dstBreaks = GetLinebreakString(aDestBreaks);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_can_insitu(aSrcBreaks != eLinebreakAny ? 1u : 0u,
                              static_cast<uint64_t>(strlen(srcBreaks)),
                              static_cast<uint64_t>(strlen(dstBreaks))) != 0u) {
#else
  if (aSrcBreaks != eLinebreakAny && strlen(srcBreaks) == 1 &&
      strlen(dstBreaks) == 1) {
#endif
    ConvertBreaksInSitu(*aIoBuffer, sourceLen, *srcBreaks, *dstBreaks);
    if (aOutLen) {
      *aOutLen = sourceLen;
    }
  } else {
    char* destBuffer;

    if (aSrcBreaks == eLinebreakAny) {
      destBuffer = ConvertUnknownBreaks(*aIoBuffer, sourceLen, dstBreaks);
    } else {
      destBuffer = ConvertBreaks(*aIoBuffer, sourceLen, srcBreaks, dstBreaks);
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lbc2_no_dst_1(destBuffer ? 1 : 0)) {
#else
    if (!destBuffer) {
#endif
      return NS_ERROR_OUT_OF_MEMORY;
    }
    *aIoBuffer = destBuffer;
    if (aOutLen) {
      *aOutLen = sourceLen;
    }
  }

  return NS_OK;
}

/*----------------------------------------------------------------------------
  ConvertUnicharLineBreaks

----------------------------------------------------------------------------*/
char16_t* nsLinebreakConverter::ConvertUnicharLineBreaks(
    const char16_t* aSrc, ELinebreakType aSrcBreaks, ELinebreakType aDestBreaks,
    int32_t aSrcLen, int32_t* aOutLen) {
  NS_ASSERTION(aDestBreaks != eLinebreakAny && aSrcBreaks != eLinebreakSpace,
               "Invalid parameter");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lbc2_no_src(aSrc ? 1 : 0)) {
#else
  if (!aSrc) {
#endif
    return nullptr;
  }

  int32_t bufLen = (aSrcLen == kIgnoreLen) ? NS_strlen(aSrc) + 1 : aSrcLen;

  char16_t* resultString;
  if (aSrcBreaks == eLinebreakAny) {
    resultString =
        ConvertUnknownBreaks(aSrc, bufLen, GetLinebreakString(aDestBreaks));
  } else
    resultString = ConvertBreaks(aSrc, bufLen, GetLinebreakString(aSrcBreaks),
                                 GetLinebreakString(aDestBreaks));

  if (aOutLen) {
    *aOutLen = bufLen;
  }
  return resultString;
}

/*----------------------------------------------------------------------------
  ConvertStringLineBreaks

----------------------------------------------------------------------------*/
nsresult nsLinebreakConverter::ConvertUnicharLineBreaksInSitu(
    char16_t** aIoBuffer, ELinebreakType aSrcBreaks, ELinebreakType aDestBreaks,
    int32_t aSrcLen, int32_t* aOutLen) {
  NS_ASSERTION(aIoBuffer && *aIoBuffer, "Null pointer passed");
  if (!aIoBuffer || !*aIoBuffer) {
    return NS_ERROR_NULL_POINTER;
  }
  NS_ASSERTION(aDestBreaks != eLinebreakAny && aSrcBreaks != eLinebreakSpace,
               "Invalid parameter");

  int32_t sourceLen =
      (aSrcLen == kIgnoreLen) ? NS_strlen(*aIoBuffer) + 1 : aSrcLen;

  // can we convert in-place?
  const char* srcBreaks = GetLinebreakString(aSrcBreaks);
  const char* dstBreaks = GetLinebreakString(aDestBreaks);

  if ((aSrcBreaks != eLinebreakAny) && (strlen(srcBreaks) == 1) &&
      (strlen(dstBreaks) == 1)) {
    ConvertBreaksInSitu(*aIoBuffer, sourceLen, *srcBreaks, *dstBreaks);
    if (aOutLen) {
      *aOutLen = sourceLen;
    }
  } else {
    char16_t* destBuffer;

    if (aSrcBreaks == eLinebreakAny) {
      destBuffer = ConvertUnknownBreaks(*aIoBuffer, sourceLen, dstBreaks);
    } else {
      destBuffer = ConvertBreaks(*aIoBuffer, sourceLen, srcBreaks, dstBreaks);
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_lbc2_no_dst_2(destBuffer ? 1 : 0)) {
#else
    if (!destBuffer) {
#endif
      return NS_ERROR_OUT_OF_MEMORY;
    }
    *aIoBuffer = destBuffer;
    if (aOutLen) {
      *aOutLen = sourceLen;
    }
  }

  return NS_OK;
}

/*----------------------------------------------------------------------------
  ConvertStringLineBreaks

----------------------------------------------------------------------------*/
nsresult nsLinebreakConverter::ConvertStringLineBreaks(
    nsString& aIoString, ELinebreakType aSrcBreaks,
    ELinebreakType aDestBreaks) {
  NS_ASSERTION(aDestBreaks != eLinebreakAny && aSrcBreaks != eLinebreakSpace,
               "Invalid parameter");

  // nothing to do
  if (aIoString.IsEmpty()) {
    return NS_OK;
  }

  nsresult rv;

  // remember the old buffer in case
  // we blow it away later
  char16_t* stringBuf = aIoString.BeginWriting(mozilla::fallible);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lbc2_no_sbuf(stringBuf ? 1 : 0)) {
#else
  if (!stringBuf) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  int32_t newLen;

  rv = ConvertUnicharLineBreaksInSitu(&stringBuf, aSrcBreaks, aDestBreaks,
                                      aIoString.Length() + 1, &newLen);
  if (NS_FAILED(rv)) {
    return rv;
  }

  const char16_t* currentBuf = aIoString.get();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_lb2_buf_changed(currentBuf == stringBuf ? 1u : 0u) != 0u) {
#else
  if (currentBuf != stringBuf) {
#endif
    aIoString.Adopt(stringBuf, newLen - 1);
  }

  return NS_OK;
}
