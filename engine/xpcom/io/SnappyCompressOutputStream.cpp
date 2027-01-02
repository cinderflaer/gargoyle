/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/SnappyCompressOutputStream.h"

#include <algorithm>

#include "nsStreamUtils.h"
#include "snappy/snappy.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

namespace mozilla {

NS_IMPL_ISUPPORTS(SnappyCompressOutputStream, nsIOutputStream);

// static
const size_t SnappyCompressOutputStream::kMaxBlockSize = snappy::kBlockSize;

SnappyCompressOutputStream::SnappyCompressOutputStream(
    nsIOutputStream* aBaseStream, size_t aBlockSize)
    : mBaseStream(aBaseStream),
      mBlockSize(
#ifdef MOZ_FIREBLOOD_GECKO
          static_cast<size_t>(fb_xpcom_snappy_clamp_block(
              static_cast<uint64_t>(aBlockSize),
              static_cast<uint64_t>(kMaxBlockSize)))
#else
          std::min(aBlockSize, kMaxBlockSize)
#endif
      ),
      mNextByte(0),
      mCompressedBufferLength(0),
      mStreamIdentifierWritten(false) {
  MOZ_ASSERT(mBlockSize > 0);

  // This implementation only supports sync base streams.  Verify this in debug
  // builds.  Note, this can be simpler than the check in
  // SnappyUncompressInputStream because we don't have to deal with the
  // nsStringInputStream oddness of being non-blocking and sync.
#ifdef DEBUG
  bool baseNonBlocking;
  nsresult rv = mBaseStream->IsNonBlocking(&baseNonBlocking);
  MOZ_ASSERT(NS_SUCCEEDED(rv));
  MOZ_ASSERT(!baseNonBlocking);
#endif
}

size_t SnappyCompressOutputStream::BlockSize() const { return mBlockSize; }

NS_IMETHODIMP
SnappyCompressOutputStream::Close() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos_has_base(mBaseStream ? 1u : 0u) == 0u) {
#else
  if (!mBaseStream) {
#endif
    return NS_OK;
  }

  nsresult rv = Flush();
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_scos2_close_flush_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  mBaseStream->Close();
  mBaseStream = nullptr;

  mBuffer = nullptr;
  mCompressedBuffer = nullptr;

  return NS_OK;
}

NS_IMETHODIMP
SnappyCompressOutputStream::Flush() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos3_no_base_1(mBaseStream ? 1 : 0)) {
#else
  if (!mBaseStream) {
#endif
    return NS_BASE_STREAM_CLOSED;
  }

  nsresult rv = FlushToBaseStream();
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_scos2_flush_base_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif

  mBaseStream->Flush();

  return NS_OK;
}

NS_IMETHODIMP
SnappyCompressOutputStream::StreamStatus() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos3_no_base_2(mBaseStream ? 1 : 0)) {
#else
  if (!mBaseStream) {
#endif
    return NS_BASE_STREAM_CLOSED;
  }
  return mBaseStream->StreamStatus();
}

NS_IMETHODIMP
SnappyCompressOutputStream::Write(const char* aBuf, uint32_t aCount,
                                  uint32_t* aResultOut) {
  return WriteSegments(NS_CopyBufferToSegment, const_cast<char*>(aBuf), aCount,
                       aResultOut);
}

NS_IMETHODIMP
SnappyCompressOutputStream::WriteFrom(nsIInputStream*, uint32_t, uint32_t*) {
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
SnappyCompressOutputStream::WriteSegments(nsReadSegmentFun aReader,
                                          void* aClosure, uint32_t aCount,
                                          uint32_t* aBytesWrittenOut) {
  *aBytesWrittenOut = 0;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos3_no_base_3(mBaseStream ? 1 : 0)) {
#else
  if (!mBaseStream) {
#endif
    return NS_BASE_STREAM_CLOSED;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos_has_buf(mBuffer ? 1u : 0u) == 0u) {
#else
  if (!mBuffer) {
#endif
    mBuffer.reset(new (fallible) char[mBlockSize]);
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_scos2_no_buf(mBuffer ? 1 : 0) != 0)) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
#else
    if (NS_WARN_IF(!mBuffer)) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
#endif
  }

#ifdef MOZ_FIREBLOOD_GECKO
  while (fb_xpcom_scos_has_count(aCount) != 0u) {
#else
  while (aCount > 0) {
#endif
    // Determine how much space is left in our flat, uncompressed buffer.
    MOZ_ASSERT(mNextByte <= mBlockSize);
#ifdef MOZ_FIREBLOOD_GECKO
    uint32_t remaining = fb_xpcom_snappy_write_remaining(
        static_cast<uint32_t>(mBlockSize), static_cast<uint32_t>(mNextByte));
#else
    uint32_t remaining = mBlockSize - mNextByte;
#endif

    // If it is full, then compress and flush the data to the base stream.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_scos_is_full(remaining) != 0u) {
#else
    if (remaining == 0) {
#endif
      nsresult rv = FlushToBaseStream();
#ifdef MOZ_FIREBLOOD_GECKO
      if (NS_WARN_IF(fb_xpcom_scos2_ws_flush_fail(static_cast<uint32_t>(rv)) !=
                     0)) {
        return rv;
      }
#else
      if (NS_WARN_IF(NS_FAILED(rv))) {
        return rv;
      }
#endif

      // Now the entire buffer should be available for copying.
      MOZ_ASSERT(!mNextByte);
      remaining = mBlockSize;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    uint32_t numToRead = fb_xpcom_snappy_chunk_to_read(remaining, aCount);
#else
    uint32_t numToRead = std::min(remaining, aCount);
#endif
    uint32_t numRead = 0;

    nsresult rv = aReader(this, aClosure, &mBuffer[mNextByte],
                          *aBytesWrittenOut, numToRead, &numRead);

    // As defined in nsIOutputStream.idl, do not pass reader func errors.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_scos2_ws_reader_fail(static_cast<uint32_t>(rv)) != 0) {
      return NS_OK;
    }
#else
    if (NS_FAILED(rv)) {
      return NS_OK;
    }
#endif

    // End-of-file
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_scos_is_eof_read(numRead) != 0u) {
#else
    if (numRead == 0) {
#endif
      return NS_OK;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    mNextByte = static_cast<size_t>(
        fb_xpcom_scos_add_next(static_cast<uint64_t>(mNextByte), numRead));
    *aBytesWrittenOut = fb_xpcom_scos_add_written(*aBytesWrittenOut, numRead);
    aCount = fb_xpcom_scos_sub_count(aCount, numRead);
#else
    mNextByte += numRead;
    *aBytesWrittenOut += numRead;
    aCount -= numRead;
#endif
  }

  return NS_OK;
}

NS_IMETHODIMP
SnappyCompressOutputStream::IsNonBlocking(bool* aNonBlockingOut) {
  *aNonBlockingOut = false;
  return NS_OK;
}

SnappyCompressOutputStream::~SnappyCompressOutputStream() { Close(); }

nsresult SnappyCompressOutputStream::FlushToBaseStream() {
  MOZ_ASSERT(mBaseStream);

  // Lazily create the compressed buffer on our first flush.  This
  // allows us to report OOM during stream operation.  This buffer
  // will then get re-used until the stream is closed.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos_has_comp_buf(mCompressedBuffer ? 1u : 0u) == 0u) {
#else
  if (!mCompressedBuffer) {
#endif
    mCompressedBufferLength = MaxCompressedBufferLength(mBlockSize);
    mCompressedBuffer.reset(new (fallible) char[mCompressedBufferLength]);
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_scos2_no_comp_buf(mCompressedBuffer ? 1 : 0) !=
                   0)) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
#else
    if (NS_WARN_IF(!mCompressedBuffer)) {
      return NS_ERROR_OUT_OF_MEMORY;
    }
#endif
  }

  // The first chunk must be a StreamIdentifier chunk.  Write it out
  // if we have not done so already.
  nsresult rv = MaybeFlushStreamIdentifier();
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_scos2_ftb_sid_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }

  // Compress the data to our internal compressed buffer.
  size_t compressedLength;
  rv = WriteCompressedData(mCompressedBuffer.get(), mCompressedBufferLength,
                           mBuffer.get(), mNextByte, &compressedLength);
  if (NS_WARN_IF(fb_xpcom_scos2_ftb_comp_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
  MOZ_ASSERT(compressedLength > 0);

  mNextByte = 0;

  // Write the compressed buffer out to the base stream.
  uint32_t numWritten = 0;
  rv = WriteAll(mCompressedBuffer.get(), compressedLength, &numWritten);
  if (NS_WARN_IF(fb_xpcom_scos2_ftb_wrall_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }

  // Compress the data to our internal compressed buffer.
  size_t compressedLength;
  rv = WriteCompressedData(mCompressedBuffer.get(), mCompressedBufferLength,
                           mBuffer.get(), mNextByte, &compressedLength);
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
  MOZ_ASSERT(compressedLength > 0);

  mNextByte = 0;

  // Write the compressed buffer out to the base stream.
  uint32_t numWritten = 0;
  rv = WriteAll(mCompressedBuffer.get(), compressedLength, &numWritten);
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif
  MOZ_ASSERT(compressedLength == numWritten);

  return NS_OK;
}

nsresult SnappyCompressOutputStream::MaybeFlushStreamIdentifier() {
  MOZ_ASSERT(mCompressedBuffer);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos_id_written(mStreamIdentifierWritten ? 1u : 0u) != 0u) {
#else
  if (mStreamIdentifierWritten) {
#endif
    return NS_OK;
  }

  // Build the StreamIdentifier in our compressed buffer.
  size_t compressedLength;
  nsresult rv = WriteStreamIdentifier(
      mCompressedBuffer.get(), mCompressedBufferLength, &compressedLength);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_xpcom_scos2_sid_enc_fail(static_cast<uint32_t>(rv)) != 0)) {
    return rv;
  }

  // Write the compressed buffer out to the base stream.
  uint32_t numWritten = 0;
  rv = WriteAll(mCompressedBuffer.get(), compressedLength, &numWritten);
  if (NS_WARN_IF(fb_xpcom_scos2_sid_wrall_fail(static_cast<uint32_t>(rv)) !=
                 0)) {
    return rv;
  }
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }

  // Write the compressed buffer out to the base stream.
  uint32_t numWritten = 0;
  rv = WriteAll(mCompressedBuffer.get(), compressedLength, &numWritten);
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return rv;
  }
#endif
  MOZ_ASSERT(compressedLength == numWritten);

  mStreamIdentifierWritten = true;

  return NS_OK;
}

nsresult SnappyCompressOutputStream::WriteAll(const char* aBuf, uint32_t aCount,
                                              uint32_t* aBytesWrittenOut) {
  *aBytesWrittenOut = 0;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_scos3_no_base_4(mBaseStream ? 1 : 0)) {
#else
  if (!mBaseStream) {
#endif
    return NS_BASE_STREAM_CLOSED;
  }

  uint32_t offset = 0;
  while (aCount > 0) {
    uint32_t numWritten = 0;
    nsresult rv = mBaseStream->Write(aBuf + offset, aCount, &numWritten);
#ifdef MOZ_FIREBLOOD_GECKO
    if (NS_WARN_IF(fb_xpcom_scos2_wrall_fail(static_cast<uint32_t>(rv)) != 0)) {
      return rv;
    }
#else
    if (NS_WARN_IF(NS_FAILED(rv))) {
      return rv;
    }
#endif
    offset += numWritten;
    aCount -= numWritten;
    *aBytesWrittenOut += numWritten;
  }

  return NS_OK;
}

}  // namespace mozilla
