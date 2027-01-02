/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * This file contains implementations of the nsIBinaryInputStream and
 * nsIBinaryOutputStream interfaces.  Together, these interfaces allows reading
 * and writing of primitive data types (integers, floating-point values,
 * booleans, etc.) to a stream in a binary, untagged, fixed-endianness format.
 * This might be used, for example, to implement network protocols or to
 * produce architecture-neutral binary disk files, i.e. ones that can be read
 * and written by both big-endian and little-endian platforms.  Output is
 * written in big-endian order (high-order byte first), as this is traditional
 * network order.
 *
 * @See nsIBinaryInputStream
 * @See nsIBinaryOutputStream
 */
#include "nsBinaryStream.h"

#include <string.h>

#include <algorithm>

#include "StaticComponents.h"
#include "js/ArrayBuffer.h"  // JS::{GetArrayBuffer{,ByteLength},IsArrayBufferObject}
#include "js/ArrayBufferMaybeShared.h"  // JS::IsImmutableArrayBufferMaybeShared
#include "js/GCAPI.h"                   // JS::AutoCheckCannotGC
#include "js/RootingAPI.h"              // JS::{Handle,Rooted}
#include "js/Value.h"                   // JS::Value
#include "mozilla/CheckedInt.h"
#include "mozilla/EndianUtils.h"
#include "mozilla/PodOperations.h"
#include "mozilla/RefPtr.h"
#include "mozilla/Span.h"
#include "mozilla/UniquePtr.h"
#include "nsCRT.h"
#include "nsComponentManagerUtils.h"
#include "nsIClassInfo.h"
#include "nsISerializable.h"
#include "nsIURI.h"       // for NS_IURI_IID
#include "nsIX509Cert.h"  // for NS_IX509CERT_IID
#include "nsString.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
static inline uint8_t FbIsLittleEndian() {
  const uint16_t v = 1u;
  return *reinterpret_cast<const uint8_t*>(&v);
}
#endif

using mozilla::AsBytes;
using mozilla::PodCopy;
using mozilla::Span;
using mozilla::UniquePtr;

static bool IsCIDSerializable(const nsID& aCID) {
  const mozilla::xpcom::StaticModule* module =
      mozilla::xpcom::StaticComponents::LookupByCID(aCID);
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_xpcom_binstream_cid_serializable(
             module ? 1u : 0u,
             (module && module->mIsSerializable) ? 1u : 0u) != 0u;
#else
  return module && module->mIsSerializable;
#endif
}

already_AddRefed<nsIObjectOutputStream> NS_NewObjectOutputStream(
    nsIOutputStream* aOutputStream) {
  MOZ_ASSERT(aOutputStream);
  auto stream = mozilla::MakeRefPtr<nsBinaryOutputStream>();

  MOZ_ALWAYS_SUCCEEDS(stream->SetOutputStream(aOutputStream));
  return stream.forget();
}

already_AddRefed<nsIObjectInputStream> NS_NewObjectInputStream(
    nsIInputStream* aInputStream) {
  MOZ_ASSERT(aInputStream);
  auto stream = mozilla::MakeRefPtr<nsBinaryInputStream>();

  MOZ_ALWAYS_SUCCEEDS(stream->SetInputStream(aInputStream));
  return stream.forget();
}

NS_IMPL_ISUPPORTS(nsBinaryOutputStream, nsIObjectOutputStream,
                  nsIBinaryOutputStream, nsIOutputStream)

NS_IMETHODIMP
nsBinaryOutputStream::Flush() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_binstream_has_out(mOutputStream ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!mOutputStream)) {
#endif
    return NS_ERROR_UNEXPECTED;
  }
  return mOutputStream->Flush();
}

NS_IMETHODIMP
nsBinaryOutputStream::Close() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_close_no_out(mOutputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mOutputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mOutputStream->Close();
}

NS_IMETHODIMP
nsBinaryOutputStream::StreamStatus() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_status_no_out(mOutputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mOutputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mOutputStream->StreamStatus();
}

NS_IMETHODIMP
nsBinaryOutputStream::Write(const char* aBuf, uint32_t aCount,
                            uint32_t* aActualBytes) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_write_no_out(mOutputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mOutputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mOutputStream->Write(aBuf, aCount, aActualBytes);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteFrom(nsIInputStream* aInStr, uint32_t aCount,
                                uint32_t* aResult) {
  MOZ_ASSERT_UNREACHABLE("WriteFrom");
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteSegments(nsReadSegmentFun aReader, void* aClosure,
                                    uint32_t aCount, uint32_t* aResult) {
  MOZ_ASSERT_UNREACHABLE("WriteSegments");
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
nsBinaryOutputStream::IsNonBlocking(bool* aNonBlocking) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_nonblk_no_out(mOutputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mOutputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mOutputStream->IsNonBlocking(aNonBlocking);
}

nsresult nsBinaryOutputStream::WriteFully(const char* aBuf, uint32_t aCount) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wfully_no_out(mOutputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mOutputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif

  nsresult rv;
  uint32_t bytesWritten;

  rv = mOutputStream->Write(aBuf, aCount, &bytesWritten);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_write_failed(NS_FAILED(rv) ? 1u : 0u) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_check_count(bytesWritten, aCount) == 0) {
    return NS_ERROR_FAILURE;
  }
#else
  if (bytesWritten != aCount) {
    return NS_ERROR_FAILURE;
  }
#endif
  return NS_OK;
}

NS_IMETHODIMP
nsBinaryOutputStream::SetOutputStream(nsIOutputStream* aOutputStream) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_binstream_has_arg(aOutputStream ? 1u : 0u) == 0u)) {
#else
  if (NS_WARN_IF(!aOutputStream)) {
#endif
    return NS_ERROR_INVALID_ARG;
  }
  mOutputStream = aOutputStream;
  mBufferAccess = do_QueryInterface(aOutputStream);
  return NS_OK;
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteBoolean(bool aBoolean) {
#ifdef MOZ_FIREBLOOD_GECKO
  return Write8(fb_xpcom_binstream_bool_to_u8(aBoolean ? 1u : 0u));
#else
  return Write8(aBoolean);
#endif
}

NS_IMETHODIMP
nsBinaryOutputStream::Write8(uint8_t aByte) {
#ifdef MOZ_FIREBLOOD_GECKO
  return WriteFully((const char*)&aByte, fb_xpcom_binstream_size_u8());
#else
  return WriteFully((const char*)&aByte, sizeof(aByte));
#endif
}

NS_IMETHODIMP
nsBinaryOutputStream::Write16(uint16_t aNum) {
#ifdef MOZ_FIREBLOOD_GECKO
  aNum = fb_xpcom_bswap16_if_le(aNum, FbIsLittleEndian());
  return WriteFully((const char*)&aNum, fb_xpcom_binstream_size_u16());
#else
  aNum = mozilla::NativeEndian::swapToBigEndian(aNum);
  return WriteFully((const char*)&aNum, sizeof(aNum));
#endif
}

NS_IMETHODIMP
nsBinaryOutputStream::Write32(uint32_t aNum) {
#ifdef MOZ_FIREBLOOD_GECKO
  aNum = fb_xpcom_bswap32_if_le(aNum, FbIsLittleEndian());
  return WriteFully((const char*)&aNum, fb_xpcom_binstream_size_u32());
#else
  aNum = mozilla::NativeEndian::swapToBigEndian(aNum);
  return WriteFully((const char*)&aNum, sizeof(aNum));
#endif
}

NS_IMETHODIMP
nsBinaryOutputStream::Write64(uint64_t aNum) {
  nsresult rv;
  uint32_t bytesWritten;

#ifdef MOZ_FIREBLOOD_GECKO
  aNum = fb_xpcom_bswap64_if_le(aNum, FbIsLittleEndian());
  rv = Write(reinterpret_cast<char*>(&aNum), fb_xpcom_binstream_size_u64(),
             &bytesWritten);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs6_write16_fail(static_cast<uint32_t>(rv))) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  if (fb_xpcom_binstream_is_exact_u64(bytesWritten) == 0u) {
    return NS_ERROR_FAILURE;
  }
#else
  aNum = mozilla::NativeEndian::swapToBigEndian(aNum);
  rv = Write(reinterpret_cast<char*>(&aNum), sizeof(aNum), &bytesWritten);
  if (NS_FAILED(rv)) {
    return rv;
  }
  if (bytesWritten != sizeof(aNum)) {
    return NS_ERROR_FAILURE;
  }
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteFloat(float aFloat) {
  static_assert(sizeof(float) == sizeof(uint32_t),
                "False assumption about sizeof(float)");
  return Write32(*reinterpret_cast<uint32_t*>(&aFloat));
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteDouble(double aDouble) {
  static_assert(sizeof(double) == sizeof(uint64_t),
                "False assumption about sizeof(double)");
  return Write64(*reinterpret_cast<uint64_t*>(&aDouble));
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteStringZ(const char* aString) {
  uint32_t length;
  nsresult rv;

  length = strlen(aString);
  rv = Write32(length);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
  return WriteFully(aString, length);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteWStringZ(const char16_t* aString) {
  uint32_t length = NS_strlen(aString);
  nsresult rv = Write32(length);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_is_zero_len(length) != 0u) {
#else
  if (length == 0) {
#endif
    return NS_OK;
  }

#ifdef IS_BIG_ENDIAN
  rv = WriteBytes(AsBytes(Span(aString, length)));
#else
  // XXX use WriteSegments here to avoid copy!
  char16_t* copy;
  char16_t temp[64];
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_use_stack_buf(length) != 0u) {
    copy = temp;
  } else {
    copy = static_cast<char16_t*>(
        malloc(static_cast<size_t>(fb_xpcom_bs2_wstr_bytes(length))));
    if (fb_xpcom_bs2_has_copy_buf(copy ? 1u : 0u) == 0u) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
  }
  NS_ASSERTION(fb_xpcom_bs2_is_aligned_u16(static_cast<uint64_t>(
                   reinterpret_cast<uintptr_t>(aString))) != 0u,
               "aString not properly aligned");
  mozilla::NativeEndian::copyAndSwapToBigEndian(copy, aString, length);
  rv = WriteBytes(AsBytes(Span(copy, length)));
  if (fb_xpcom_bs2_is_heap_buf(copy != temp ? 1u : 0u) != 0u) {
    free(copy);
  }
#else
  if (length <= 64) {
    copy = temp;
  } else {
    copy = static_cast<char16_t*>(malloc(length * sizeof(char16_t)));
    if (!copy) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
  }
  NS_ASSERTION((uintptr_t(aString) & 0x1) == 0, "aString not properly aligned");
  mozilla::NativeEndian::copyAndSwapToBigEndian(copy, aString, length);
  rv = WriteBytes(AsBytes(Span(copy, length)));
  if (copy != temp) {
    free(copy);
  }
#endif
#endif

  return rv;
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteUtf8Z(const char16_t* aString) {
  return WriteStringZ(NS_ConvertUTF16toUTF8(aString).get());
}

nsresult nsBinaryOutputStream::WriteBytes(Span<const uint8_t> aBytes) {
  nsresult rv;
  uint32_t bytesWritten;

  rv = Write(reinterpret_cast<const char*>(aBytes.Elements()), aBytes.Length(),
             &bytesWritten);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
    return rv;
  }
  if (fb_xpcom_bs2_short_write(bytesWritten,
                               static_cast<uint64_t>(aBytes.Length())) != 0u) {
    return NS_ERROR_FAILURE;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
  if (bytesWritten != aBytes.Length()) {
    return NS_ERROR_FAILURE;
  }
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteBytesFromJS(const char* aString, uint32_t aLength) {
  return WriteBytes(AsBytes(Span(aString, aLength)));
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteByteArray(const nsTArray<uint8_t>& aByteArray) {
  return WriteBytes(aByteArray);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteObject(nsISupports* aObject, bool aIsStrongRef) {
  return WriteCompoundObject(aObject, NS_GET_IID(nsISupports), aIsStrongRef);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteSingleRefObject(nsISupports* aObject) {
  return WriteCompoundObject(aObject, NS_GET_IID(nsISupports), true);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteCompoundObject(nsISupports* aObject,
                                          const nsIID& aIID,
                                          bool aIsStrongRef) {
  nsCOMPtr<nsIClassInfo> classInfo = do_QueryInterface(aObject);
  nsCOMPtr<nsISerializable> serializable = do_QueryInterface(aObject);

  // Can't deal with weak refs
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs2_is_weak_ref(aIsStrongRef ? 1u : 0u) != 0u)) {
    return NS_ERROR_UNEXPECTED;
  }
  if (NS_WARN_IF(fb_xpcom_bs2_missing_obj_iface(
                     classInfo ? 1u : 0u, serializable ? 1u : 0u) != 0u)) {
    return NS_ERROR_NOT_AVAILABLE;
  }
#else
  if (NS_WARN_IF(!aIsStrongRef)) {
    return NS_ERROR_UNEXPECTED;
  }
  if (NS_WARN_IF(!classInfo) || NS_WARN_IF(!serializable)) {
    return NS_ERROR_NOT_AVAILABLE;
  }
#endif

  nsCID cid;
  nsresult rv = classInfo->GetClassIDNoAlloc(&cid);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    std::unique_ptr<nsCID> cidptr;
    rv = classInfo->GetClassID(mozilla::getter_Transfers(cidptr));
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_bs5_wobj_cid_failed(static_cast<uint32_t>(rv)) !=
                   0)) {
      return rv;
    }
#else
    if (NS_WARN_IF(NS_FAILED(rv))) {
      return rv;
    }
#endif

    cid = *cidptr;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs2_not_serializable(IsCIDSerializable(cid) ? 1u : 0u) != 0u)) {
#else
  if (NS_WARN_IF(!IsCIDSerializable(cid))) {
#endif
    MOZ_ASSERT_UNREACHABLE(
        "static component entry was not marked as serializable for "
        "nsISerializable");
    return NS_ERROR_NOT_AVAILABLE;
  }

  rv = WriteID(cid);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wobj_wid_cid_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = WriteID(aIID);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wobj_wid_iid_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  return serializable->Write(this);
}

NS_IMETHODIMP
nsBinaryOutputStream::WriteID(const nsIID& aIID) {
  nsresult rv = Write32(aIID.m0);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wid_m0_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = Write16(aIID.m1);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wid_m1_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = Write16(aIID.m2);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wid_m2_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = WriteBytes(aIID.m3);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_wid_m3_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  return NS_OK;
}

NS_IMETHODIMP_(char*)
nsBinaryOutputStream::GetBuffer(uint32_t aLength, uint32_t aAlignMask) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_has_buf_access(mBufferAccess ? 1u : 0u) != 0u) {
#else
  if (mBufferAccess) {
#endif
    return mBufferAccess->GetBuffer(aLength, aAlignMask);
  }
  return nullptr;
}

NS_IMETHODIMP_(void)
nsBinaryOutputStream::PutBuffer(char* aBuffer, uint32_t aLength) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs2_has_buf_access(mBufferAccess ? 1u : 0u) != 0u) {
#else
  if (mBufferAccess) {
#endif
    mBufferAccess->PutBuffer(aBuffer, aLength);
  }
}

NS_IMPL_ISUPPORTS(nsBinaryInputStream, nsIObjectInputStream,
                  nsIBinaryInputStream, nsIInputStream)

NS_IMETHODIMP
nsBinaryInputStream::Available(uint64_t* aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs2_missing_in_stream(mInputStream ? 1u : 0u) != 0u)) {
#else
  if (NS_WARN_IF(!mInputStream)) {
#endif
    return NS_ERROR_UNEXPECTED;
  }
  return mInputStream->Available(aResult);
}

NS_IMETHODIMP
nsBinaryInputStream::StreamStatus() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_istatus_no_in(mInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mInputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mInputStream->StreamStatus();
}

NS_IMETHODIMP
nsBinaryInputStream::Read(char* aBuffer, uint32_t aCount, uint32_t* aNumRead) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_iread_no_in(mInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mInputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif

  // mInputStream might give us short reads, so deal with that.
  uint32_t totalRead = 0;

  uint32_t bytesRead;
  do {
    nsresult rv = mInputStream->Read(aBuffer, aCount, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bin_is_short_read_ok(static_cast<uint32_t>(rv),
                                      static_cast<uint32_t>(NS_BASE_STREAM_WOULD_BLOCK),
                                      totalRead) != 0u) {
#else
    if (rv == NS_BASE_STREAM_WOULD_BLOCK && totalRead != 0) {
#endif
      // We already read some data.  Return it.
      break;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bs5_iread_rv_fail(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
    totalRead = fb_xpcom_bin_add_read(totalRead, bytesRead);
    aBuffer += bytesRead;
    aCount = fb_xpcom_bin_read_rem(aCount, bytesRead);
  } while (fb_xpcom_bin_read_continue(aCount, bytesRead) != 0u);
#else
    totalRead += bytesRead;
    aBuffer += bytesRead;
    aCount -= bytesRead;
  } while (aCount != 0 && bytesRead != 0);
#endif

  *aNumRead = totalRead;

  return NS_OK;
}

// when forwarding ReadSegments to mInputStream, we need to make sure
// 'this' is being passed to the writer each time. To do this, we need
// a thunking function which keeps the real input stream around.

// the closure wrapper
struct MOZ_STACK_CLASS ReadSegmentsClosure {
  nsCOMPtr<nsIInputStream> mRealInputStream;
  void* mRealClosure;
  nsWriteSegmentFun mRealWriter;
  nsresult mRealResult;
  uint32_t mBytesRead;  // to properly implement aToOffset
};

// the thunking function
static nsresult ReadSegmentForwardingThunk(nsIInputStream* aStream,
                                           void* aClosure,
                                           const char* aFromSegment,
                                           uint32_t aToOffset, uint32_t aCount,
                                           uint32_t* aWriteCount) {
  ReadSegmentsClosure* thunkClosure =
      reinterpret_cast<ReadSegmentsClosure*>(aClosure);

  NS_ASSERTION(NS_SUCCEEDED(thunkClosure->mRealResult),
               "How did this get to be a failure status?");

  thunkClosure->mRealResult = thunkClosure->mRealWriter(
      thunkClosure->mRealInputStream, thunkClosure->mRealClosure, aFromSegment,
      thunkClosure->mBytesRead + aToOffset, aCount, aWriteCount);

  return thunkClosure->mRealResult;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadSegments(nsWriteSegmentFun aWriter, void* aClosure,
                                  uint32_t aCount, uint32_t* aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_irseg_no_in(mInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mInputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif

  ReadSegmentsClosure thunkClosure = {this, aClosure, aWriter, NS_OK, 0};

  // mInputStream might give us short reads, so deal with that.
  uint32_t bytesRead;
  do {
    nsresult rv = mInputStream->ReadSegments(ReadSegmentForwardingThunk,
                                             &thunkClosure, aCount, &bytesRead);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bin_is_short_read_ok(static_cast<uint32_t>(rv),
                                      static_cast<uint32_t>(NS_BASE_STREAM_WOULD_BLOCK),
                                      thunkClosure.mBytesRead) != 0u) {
#else
    if (rv == NS_BASE_STREAM_WOULD_BLOCK && thunkClosure.mBytesRead != 0) {
#endif
      // We already read some data.  Return it.
      break;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bs5_irseg_rv_fail(static_cast<uint32_t>(rv)) != 0) {
      return rv;
    }
#else
    if (NS_FAILED(rv)) {
      return rv;
    }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
    thunkClosure.mBytesRead = fb_xpcom_bin_add_read(thunkClosure.mBytesRead, bytesRead);
    aCount = fb_xpcom_bin_read_rem(aCount, bytesRead);
  } while (fb_xpcom_bin_read_seg_continue(aCount, bytesRead,
                                          NS_SUCCEEDED(thunkClosure.mRealResult) ? 1u : 0u) != 0u);
#else
    thunkClosure.mBytesRead += bytesRead;
    aCount -= bytesRead;
  } while (aCount != 0 && bytesRead != 0 &&
           NS_SUCCEEDED(thunkClosure.mRealResult));
#endif

  *aResult = thunkClosure.mBytesRead;

  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::IsNonBlocking(bool* aNonBlocking) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_inonblk_no_in(mInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mInputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mInputStream->IsNonBlocking(aNonBlocking);
}

NS_IMETHODIMP
nsBinaryInputStream::Close() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_iclose_no_in(mInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }
#else
  if (NS_WARN_IF(!mInputStream)) {
    return NS_ERROR_UNEXPECTED;
  }
#endif
  return mInputStream->Close();
}

NS_IMETHODIMP
nsBinaryInputStream::SetInputStream(nsIInputStream* aInputStream) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_setin_no_arg(aInputStream ? 1 : 0) != 0)) {
    return NS_ERROR_INVALID_ARG;
  }
#else
  if (NS_WARN_IF(!aInputStream)) {
    return NS_ERROR_INVALID_ARG;
  }
#endif
  mInputStream = aInputStream;
  mBufferAccess = do_QueryInterface(aInputStream);
  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadBoolean(bool* aBoolean) {
  uint8_t byteResult;
  nsresult rv = Read8(&byteResult);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs5_rbool_rv_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  *aBoolean = fb_xpcom_bin_bool_from_u8(byteResult) != 0u;
#else
  *aBoolean = !!byteResult;
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::Read8(uint8_t* aByte) {
  nsresult rv;
  uint32_t bytesRead;

  rv = Read(reinterpret_cast<char*>(aByte), sizeof(*aByte), &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs5_r8_rv_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_check_count(bytesRead, 1u) == 0) {
    return NS_ERROR_FAILURE;
  }
#else
  if (bytesRead != 1) {
    return NS_ERROR_FAILURE;
  }
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::Read16(uint16_t* aNum) {
  uint32_t bytesRead;
  nsresult rv = Read(reinterpret_cast<char*>(aNum), sizeof(*aNum), &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs5_r16_rv_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_check_count(bytesRead, sizeof(*aNum)) == 0) {
    return NS_ERROR_FAILURE;
  }
  *aNum = fb_xpcom_bswap16_if_le(*aNum, FbIsLittleEndian());
#else
  if (bytesRead != sizeof(*aNum)) {
    return NS_ERROR_FAILURE;
  }
  *aNum = mozilla::NativeEndian::swapFromBigEndian(*aNum);
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::Read32(uint32_t* aNum) {
  uint32_t bytesRead;
  nsresult rv = Read(reinterpret_cast<char*>(aNum), sizeof(*aNum), &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs5_r32_rv_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_check_count(bytesRead, sizeof(*aNum)) == 0) {
    return NS_ERROR_FAILURE;
  }
  *aNum = fb_xpcom_bswap32_if_le(*aNum, FbIsLittleEndian());
#else
  if (bytesRead != sizeof(*aNum)) {
    return NS_ERROR_FAILURE;
  }
  *aNum = mozilla::NativeEndian::swapFromBigEndian(*aNum);
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::Read64(uint64_t* aNum) {
  uint32_t bytesRead;
  nsresult rv = Read(reinterpret_cast<char*>(aNum), sizeof(*aNum), &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs5_r64_rv_fail(static_cast<uint32_t>(rv)) != 0) {
    return rv;
  }
#else
  if (NS_FAILED(rv)) {
    return rv;
  }
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_binstream_check_count(bytesRead, sizeof(*aNum)) == 0) {
    return NS_ERROR_FAILURE;
  }
  *aNum = fb_xpcom_bswap64_if_le(*aNum, FbIsLittleEndian());
#else
  if (bytesRead != sizeof(*aNum)) {
    return NS_ERROR_FAILURE;
  }
  *aNum = mozilla::NativeEndian::swapFromBigEndian(*aNum);
#endif
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadFloat(float* aFloat) {
  static_assert(sizeof(float) == sizeof(uint32_t),
                "False assumption about sizeof(float)");
  return Read32(reinterpret_cast<uint32_t*>(aFloat));
}

NS_IMETHODIMP
nsBinaryInputStream::ReadDouble(double* aDouble) {
  static_assert(sizeof(double) == sizeof(uint64_t),
                "False assumption about sizeof(double)");
  return Read64(reinterpret_cast<uint64_t*>(aDouble));
}

static nsresult WriteSegmentToCString(nsIInputStream* aStream, void* aClosure,
                                      const char* aFromSegment,
                                      uint32_t aToOffset, uint32_t aCount,
                                      uint32_t* aWriteCount) {
  nsACString* outString = static_cast<nsACString*>(aClosure);

  outString->Append(aFromSegment, aCount);

  *aWriteCount = aCount;

  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadCString(nsACString& aString) {
  nsresult rv;
  uint32_t length, bytesRead;

  rv = Read32(&length);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

  aString.Truncate();
  rv = ReadSegments(WriteSegmentToCString, &aString, length, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_read_cstr_fail(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_bytes_ne(bytesRead, length) != 0u) {
#else
  if (bytesRead != length) {
#endif
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

// sometimes, WriteSegmentToString will be handed an odd-number of
// bytes, which means we only have half of the last char16_t
struct WriteStringClosure {
  char16_t* mWriteCursor;
  bool mHasCarryoverByte;
  char mCarryoverByte;
};

// there are a few cases we have to account for here:
// * even length buffer, no carryover - easy, just append
// * odd length buffer, no carryover - the last byte needs to be saved
//                                     for carryover
// * odd length buffer, with carryover - first byte needs to be used
//                              with the carryover byte, and
//                              the rest of the even length
//                              buffer is appended as normal
// * even length buffer, with carryover - the first byte needs to be
//                              used with the previous carryover byte.
//                              this gives you an odd length buffer,
//                              so you have to save the last byte for
//                              the next carryover

// same version of the above, but with correct casting and endian swapping
static nsresult WriteSegmentToString(nsIInputStream* aStream, void* aClosure,
                                     const char* aFromSegment,
                                     uint32_t aToOffset, uint32_t aCount,
                                     uint32_t* aWriteCount) {
  MOZ_ASSERT(aCount > 0, "Why are we being told to write 0 bytes?");
  static_assert(sizeof(char16_t) == 2, "We can't handle other sizes!");

  WriteStringClosure* closure = static_cast<WriteStringClosure*>(aClosure);
  char16_t* cursor = closure->mWriteCursor;

  // we're always going to consume the whole buffer no matter what
  // happens, so take care of that right now.. that allows us to
  // tweak aCount later. Do NOT move this!
  *aWriteCount = aCount;

  // if the last Write had an odd-number of bytes read, then
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_has_carryover(closure->mHasCarryoverByte ? 1u : 0u) != 0u) {
#else
  if (closure->mHasCarryoverByte) {
#endif
    // re-create the two-byte sequence we want to work with
    char bytes[2] = {closure->mCarryoverByte, *aFromSegment};
    *cursor = *(char16_t*)bytes;
    // Now the little endianness dance
    mozilla::NativeEndian::swapToBigEndianInPlace(cursor, 1);
    ++cursor;

    // now skip past the first byte of the buffer.. code from here
    // can assume normal operations, but should not assume aCount
    // is relative to the ORIGINAL buffer
    ++aFromSegment;
    --aCount;

    closure->mHasCarryoverByte = false;
  }

  // this array is possibly unaligned... be careful how we access it!
  const char16_t* unicodeSegment =
      reinterpret_cast<const char16_t*>(aFromSegment);

  // calculate number of full characters in segment (aCount could be odd!)
#ifdef MOZ_FIREBLOOD_GECKO
  uint32_t segmentLength = fb_xpcom_bs3_half_count(aCount);
#else
  uint32_t segmentLength = aCount / sizeof(char16_t);
#endif

  // copy all data into our aligned buffer.  byte swap if necessary.
  // cursor may be unaligned, so we cannot use copyAndSwapToBigEndian directly
  memcpy(cursor, unicodeSegment, segmentLength * sizeof(char16_t));
  char16_t* end = cursor + segmentLength;
  mozilla::NativeEndian::swapToBigEndianInPlace(cursor, segmentLength);
  closure->mWriteCursor = end;

  // remember this is the modifed aCount and aFromSegment,
  // so that will take into account the fact that we might have
  // skipped the first byte in the buffer
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_odd_len(aCount) != 0u) {
#else
  if (aCount % sizeof(char16_t) != 0) {
#endif
    // we must have had a carryover byte, that we'll need the next
    // time around
    closure->mCarryoverByte = aFromSegment[aCount - 1];
    closure->mHasCarryoverByte = true;
  }

  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadString(nsAString& aString) {
  nsresult rv;
  uint32_t length, bytesRead;

  rv = Read32(&length);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_read_str_rv_fail(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_len_zero(length) != 0u) {
#else
  if (length == 0) {
#endif
    aString.Truncate();
    return NS_OK;
  }

  mozilla::CheckedUint32 byteLength(length);
  byteLength *= sizeof(char16_t);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_byte_len_invalid(byteLength.isValid() ? 1u : 0u) != 0u) {
#else
  if (!byteLength.isValid()) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  // pre-allocate output buffer, and get direct access to buffer...
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_set_len_failed(
          aString.SetLength(length, mozilla::fallible) ? 1u : 0u) != 0u) {
#else
  if (!aString.SetLength(length, mozilla::fallible)) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  WriteStringClosure closure;
  closure.mWriteCursor = aString.BeginWriting();
  closure.mHasCarryoverByte = false;

  rv = ReadSegments(WriteSegmentToString, &closure, byteLength.value(),
                    &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_str_seg_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_str_bytes_ne(bytesRead, byteLength.value()) != 0u) {
#else
  if (bytesRead != byteLength.value()) {
#endif
    return NS_ERROR_FAILURE;
  }

  NS_ASSERTION(!closure.mHasCarryoverByte, "some strange stream corruption!");

  return NS_OK;
}

nsresult nsBinaryInputStream::ReadBytesToBuffer(uint32_t aLength,
                                                uint8_t* aBuffer) {
  uint32_t bytesRead;
  nsresult rv = Read(reinterpret_cast<char*>(aBuffer), aLength, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_buf_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    return rv;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_buf_bytes_ne(bytesRead, aLength) != 0u) {
#else
  if (bytesRead != aLength) {
#endif
    return NS_ERROR_FAILURE;
  }

  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadBytes(uint32_t aLength, char** aResult) {
  char* s = static_cast<char*>(malloc(aLength));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_alloc_null(s ? 1u : 0u) != 0u) {
#else
  if (!s) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  nsresult rv = ReadBytesToBuffer(aLength, reinterpret_cast<uint8_t*>(s));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_bytes_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    free(s);
    return rv;
  }

  *aResult = s;
  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadByteArray(uint32_t aLength,
                                   nsTArray<uint8_t>& aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_ba_set_len_fail(
          aResult.SetLength(aLength, mozilla::fallible) ? 1u : 0u) != 0u) {
#else
  if (!aResult.SetLength(aLength, mozilla::fallible)) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }
  nsresult rv = ReadBytesToBuffer(aLength, aResult.Elements());
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_ba_rv_failed(static_cast<uint32_t>(rv)) != 0u) {
#else
  if (NS_FAILED(rv)) {
#endif
    aResult.Clear();
  }
  return rv;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadArrayBuffer(uint64_t aLength,
                                     JS::Handle<JS::Value> aBuffer,
                                     JSContext* aCx, uint64_t* aReadLength) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_obj_check(aBuffer.isObject() ? 1u : 0u) == 0u) {
#else
  if (!aBuffer.isObject()) {
#endif
    return NS_ERROR_FAILURE;
  }
  JS::Rooted<JSObject*> buffer(aCx, &aBuffer.toObject());
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_not_ab_obj(JS::IsArrayBufferObject(buffer) ? 1u : 0u) !=
      0u) {
#else
  if (!JS::IsArrayBufferObject(buffer)) {
#endif
    return NS_ERROR_FAILURE;
  }

  size_t bufferLength = JS::GetArrayBufferByteLength(buffer);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_buf_too_small(static_cast<uint64_t>(bufferLength),
                                    aLength) != 0u) {
#else
  if (bufferLength < aLength) {
#endif
    return NS_ERROR_FAILURE;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_is_immutable_ab(
          JS::IsImmutableArrayBufferMaybeShared(buffer) ? 1u : 0u) != 0u) {
#else
  if (JS::IsImmutableArrayBufferMaybeShared(buffer)) {
#endif
    return NS_ERROR_FAILURE;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  uint32_t bufSize = fb_xpcom_bs3_clamp_buf_4k(aLength);
#else
  uint32_t bufSize = std::min<uint64_t>(aLength, 4096);
#endif
  auto buf = std::make_unique<char[]>(bufSize);

  uint64_t pos = 0;
  *aReadLength = 0;
  do {
    // Read data into temporary buffer.
    uint32_t bytesRead;
#ifdef MOZ_FIREBLOOD_GECKO
    uint32_t amount = fb_xpcom_bs3_clamp_read_amt(aLength - pos, bufSize);
#else
    uint32_t amount = std::min<uint64_t>(aLength - pos, bufSize);
#endif
    nsresult rv = Read(buf.get(), amount, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_bs4_ab_read_failed(static_cast<uint32_t>(rv)) !=
                   0u)) {
#else
    if (NS_WARN_IF(NS_FAILED(rv))) {
#endif
      return rv;
    }
    MOZ_ASSERT(bytesRead <= amount);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bs3_is_zero_read(bytesRead) != 0u) {
#else
    if (bytesRead == 0) {
#endif
      break;
    }

    // Copy data into actual buffer.

    JS::AutoCheckCannotGC nogc;
    bool isShared;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bs3_buf_len_changed(
            static_cast<uint64_t>(bufferLength),
            static_cast<uint64_t>(JS::GetArrayBufferByteLength(buffer))) !=
        0u) {
#else
    if (bufferLength != JS::GetArrayBufferByteLength(buffer)) {
#endif
      return NS_ERROR_FAILURE;
    }

    char* data = reinterpret_cast<char*>(
        JS::GetArrayBufferData(buffer, &isShared, nogc));
    MOZ_ASSERT(!isShared);  // Implied by JS::GetArrayBufferData()
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_bs3_has_data_ptr(data ? 1u : 0u) == 0u) {
#else
    if (!data) {
#endif
      return NS_ERROR_FAILURE;
    }

    *aReadLength += bytesRead;
    PodCopy(data + pos, buf.get(), bytesRead);

    pos += bytesRead;
#ifdef MOZ_FIREBLOOD_GECKO
  } while (fb_xpcom_bs3_more_to_read(pos, aLength) != 0u);
#else
  } while (pos < aLength);
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsBinaryInputStream::ReadObject(bool aIsStrongRef, nsISupports** aObject) {
  nsCID cid;
  nsIID iid;
  nsresult rv = ReadID(&cid);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_robj_cid_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = ReadID(&iid);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_robj_iid_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  // HACK: Intercept old (pre-gecko6) nsIURI IID, and replace with
  // the updated IID, so that we're QI'ing to an actual interface.
  // (As soon as we drop support for upgrading from pre-gecko6, we can
  // remove this chunk.)
  static const nsIID oldURIiid = {
      0x7a22cc0,
      0xce5,
      0x11d3,
      {0x93, 0x31, 0x0, 0x10, 0x4b, 0xa0, 0xfd, 0x40}};

  // hackaround for bug 670542
  static const nsIID oldURIiid2 = {
      0xd6d04c36,
      0x0fa4,
      0x4db3,
      {0xbe, 0x05, 0x4a, 0x18, 0x39, 0x71, 0x03, 0xe2}};

  // hackaround for bug 682031
  static const nsIID oldURIiid3 = {
      0x12120b20,
      0x0929,
      0x40e9,
      {0x88, 0xcf, 0x6e, 0x08, 0x76, 0x6e, 0x8b, 0x23}};

  // hackaround for bug 1195415
  static const nsIID oldURIiid4 = {
      0x395fe045,
      0x7d18,
      0x4adb,
      {0xa3, 0xfd, 0xaf, 0x98, 0xc8, 0xa1, 0xaf, 0x11}};

  if (iid.Equals(oldURIiid) || iid.Equals(oldURIiid2) ||
      iid.Equals(oldURIiid3) || iid.Equals(oldURIiid4)) {
    const nsIID newURIiid = NS_IURI_IID;
    iid = newURIiid;
  }

  // Hack around bug 1508939
  // The old CSP serialization can't be handled cleanly when
  // it's embedded in an old style principal
  static const nsIID oldCSPiid = {
      0xb3c4c0ae,
      0xbd5e,
      0x4cad,
      {0x87, 0xe0, 0x8d, 0x21, 0x0d, 0xbb, 0x3f, 0x9f}};
  if (iid.Equals(oldCSPiid)) {
    return NS_ERROR_FAILURE;
  }
  // END HACK

  // HACK:  Service workers store resource security info on disk in the dom
  //        Cache API.  When the uuid of the nsIX509Cert interface changes
  //        these serialized objects cannot be loaded any more.  This hack
  //        works around this issue.

  // hackaround for bug 1247580 (FF45 to FF46 transition)
  static const nsIID oldCertIID = {
      0xf8ed8364,
      0xced9,
      0x4c6e,
      {0x86, 0xba, 0x48, 0xaf, 0x53, 0xc3, 0x93, 0xe6}};

  if (iid.Equals(oldCertIID)) {
    const nsIID newCertIID = NS_IX509CERT_IID;
    iid = newCertIID;
  }
  // END HACK

#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_robj_not_ser(IsCIDSerializable(cid) ? 1 : 0) !=
                 0)) {
    return NS_ERROR_NOT_AVAILABLE;
  }

  nsCOMPtr<nsISupports> object = do_CreateInstance(cid, &rv);
  if (NS_WARN_IF(fb_xpcom_bs5_robj_create_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }

  nsCOMPtr<nsISerializable> serializable = do_QueryInterface(object);
  if (NS_WARN_IF(fb_xpcom_bs5_robj_no_qi_ser(serializable ? 1 : 0) != 0)) {
    return NS_ERROR_UNEXPECTED;
  }

  rv = serializable->Read(this);
  if (NS_WARN_IF(fb_xpcom_bs5_robj_read_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(!IsCIDSerializable(cid))) {
    return NS_ERROR_NOT_AVAILABLE;
  }

  nsCOMPtr<nsISupports> object = do_CreateInstance(cid, &rv);
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }

  nsCOMPtr<nsISerializable> serializable = do_QueryInterface(object);
  if (NS_WARN_IF(!serializable)) {
    return NS_ERROR_UNEXPECTED;
  }

  rv = serializable->Read(this);
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  return object->QueryInterface(iid, reinterpret_cast<void**>(aObject));
}

NS_IMETHODIMP
nsBinaryInputStream::ReadID(nsID* aResult) {
  nsresult rv = Read32(&aResult->m0);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_rid_m0_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = Read16(&aResult->m1);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_rid_m1_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  rv = Read16(&aResult->m2);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_rid_m2_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  const uint32_t toRead = sizeof(aResult->m3);
  uint32_t bytesRead = 0;
  rv = Read(reinterpret_cast<char*>(&aResult->m3[0]), toRead, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_bs5_rid_m3_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }
  if (fb_xpcom_bs5_rid_short_read(bytesRead, toRead) != 0) {
    return NS_ERROR_FAILURE;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
  if (bytesRead != toRead) {
    return NS_ERROR_FAILURE;
  }
#endif

  return NS_OK;
}

NS_IMETHODIMP_(char*)
nsBinaryInputStream::GetBuffer(uint32_t aLength, uint32_t aAlignMask) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs3_has_buf_access(mBufferAccess ? 1u : 0u) != 0u) {
#else
  if (mBufferAccess) {
#endif
    return mBufferAccess->GetBuffer(aLength, aAlignMask);
  }
  return nullptr;
}

NS_IMETHODIMP_(void)
nsBinaryInputStream::PutBuffer(char* aBuffer, uint32_t aLength) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_bs4_put_has_access(mBufferAccess ? 1u : 0u) != 0u) {
#else
  if (mBufferAccess) {
#endif
    mBufferAccess->PutBuffer(aBuffer, aLength);
  }
}
