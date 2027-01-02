/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsHtml5String.h"
#include "nsCharTraits.h"
#include "nsHtml5TreeBuilder.h"
#include "mozilla/StringBuffer.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

using mozilla::StringBuffer;

void nsHtml5String::ToString(nsAString& aString) {
  switch (GetKind()) {
    case eStringBuffer:
      aString.Assign(AsStringBuffer(), Length());
      return;
    case eAtom:
      AsAtom()->ToString(aString);
      return;
    case eEmpty:
      aString.Truncate();
      return;
    default:
      aString.Truncate();
      aString.SetIsVoid(true);
      return;
  }
}

void nsHtml5String::MoveToString(nsAString& aString) {
  switch (GetKind()) {
    case eStringBuffer:
      aString.Assign(already_AddRefed<mozilla::StringBuffer>(AsStringBuffer()),
                     Length());
      break;
    case eAtom: {
      nsAtom* atom = AsAtom();
      atom->ToString(aString);
      atom->Release();
    } break;
    case eEmpty:
      aString.Truncate();
      break;
    default:
      aString.Truncate();
      aString.SetIsVoid(true);
      break;
  }
  mBits = eNull;
}

void nsHtml5String::CopyToBuffer(char16_t* aBuffer) const {
  memcpy(aBuffer, AsPtr(), Length() * sizeof(char16_t));
}

bool nsHtml5String::LowerCaseEqualsASCII(const char* aLowerCaseLiteral) const {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_xpcom_html5_lower_equals_ascii_u16(
             reinterpret_cast<const uint16_t*>(AsPtr()), Length(),
             reinterpret_cast<const uint8_t*>(aLowerCaseLiteral)) != 0;
#else
  return !nsCharTraits<char16_t>::compareLowerCaseToASCIINullTerminated(
      AsPtr(), Length(), aLowerCaseLiteral);
#endif
}

bool nsHtml5String::EqualsASCII(const char* aLiteral) const {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_xpcom_html5_equals_ascii_u16(
             reinterpret_cast<const uint16_t*>(AsPtr()), Length(),
             reinterpret_cast<const uint8_t*>(aLiteral)) != 0;
#else
  return !nsCharTraits<char16_t>::compareASCIINullTerminated(AsPtr(), Length(),
                                                             aLiteral);
#endif
}

bool nsHtml5String::LowerCaseStartsWithASCII(
    const char* aLowerCaseLiteral) const {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_xpcom_html5_lower_starts_ascii_u16(
             reinterpret_cast<const uint16_t*>(AsPtr()), Length(),
             reinterpret_cast<const uint8_t*>(aLowerCaseLiteral)) != 0;
#else
  const char* litPtr = aLowerCaseLiteral;
  const char16_t* strPtr = AsPtr();
  const char16_t* end = strPtr + Length();
  char16_t litChar;
  while ((litChar = *litPtr)) {
    MOZ_ASSERT(!(litChar >= 'A' && litChar <= 'Z'),
               "Literal isn't in lower case.");
    if (strPtr == end) {
      return false;
    }
    char16_t strChar = *strPtr;
    if (strChar >= 'A' && strChar <= 'Z') {
      strChar += 0x20;
    }
    if (litChar != strChar) {
      return false;
    }
    ++litPtr;
    ++strPtr;
  }
  return true;
#endif
}

bool nsHtml5String::Equals(nsHtml5String aOther) const {
  MOZ_ASSERT(operator bool());
  MOZ_ASSERT(aOther);
  if (Length() != aOther.Length()) {
    return false;
  }
  return !memcmp(AsPtr(), aOther.AsPtr(), Length() * sizeof(char16_t));
}

nsHtml5String nsHtml5String::Clone() {
  switch (GetKind()) {
    case eStringBuffer:
      AsStringBuffer()->AddRef();
      break;
    case eAtom:
      AsAtom()->AddRef();
      break;
    default:
      break;
  }
  return nsHtml5String(mBits);
}

void nsHtml5String::Release() {
  switch (GetKind()) {
    case eStringBuffer:
      AsStringBuffer()->Release();
      break;
    case eAtom:
      AsAtom()->Release();
      break;
    default:
      break;
  }
  mBits = eNull;
}

// static
nsHtml5String nsHtml5String::FromBuffer(char16_t* aBuffer, int32_t aLength,
                                        nsHtml5TreeBuilder* aTreeBuilder) {
  nsHtml5String value = FromBuffer(aBuffer, aLength, mozilla::fallible);
  if (MOZ_LIKELY(value)) {
    return value;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_no_tb(aTreeBuilder ? 1 : 0)) {
#else
  if (!aTreeBuilder) {
#endif
    MOZ_CRASH("Out of memory.");
  }
  aTreeBuilder->MarkAsBroken(NS_ERROR_OUT_OF_MEMORY);
  RefPtr<StringBuffer> buffer = StringBuffer::Alloc(2 * sizeof(char16_t));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_no_buf_1(buffer ? 1 : 0)) {
#else
  if (!buffer) {
#endif
    MOZ_CRASH(
        "Out of memory so badly that couldn't even allocate placeholder.");
  }
  char16_t* data = reinterpret_cast<char16_t*>(buffer->Data());
  data[0] = 0xFFFD;
  data[1] = 0;
  return nsHtml5String(reinterpret_cast<uintptr_t>(buffer.forget().take()) |
                       eStringBuffer);
}

// static
nsHtml5String nsHtml5String::FromBuffer(const char16_t* aBuffer,
                                        int32_t aLength,
                                        const mozilla::fallible_t&) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_zero_len_1(aLength ? 1 : 0)) {
#else
  if (!aLength) {
#endif
    return nsHtml5String(eEmpty);
  }
  // Work with StringBuffer directly to make sure that storage is actually
  // StringBuffer and to make sure the allocation strategy matches
  // nsAttrValue::GetStringBuffer, so that it doesn't need to reallocate and
  // copy.
  RefPtr<StringBuffer> buffer = StringBuffer::Create(aBuffer, aLength);
  if (MOZ_UNLIKELY(!buffer)) {
    return nullptr;
  }
  return nsHtml5String(reinterpret_cast<uintptr_t>(buffer.forget().take()) |
                       eStringBuffer);
}

// static
nsHtml5String nsHtml5String::FromLiteral(const char* aLiteral) {
  size_t length = std::strlen(aLiteral);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_zero_len_2(length ? 1 : 0)) {
#else
  if (!length) {
#endif
    return nsHtml5String(eEmpty);
  }
  // Work with StringBuffer directly to make sure that storage is actually
  // StringBuffer and to make sure the allocation strategy matches
  // nsAttrValue::GetStringBuffer, so that it doesn't need to reallocate and
  // copy.
  RefPtr<StringBuffer> buffer(
      StringBuffer::Alloc((length + 1) * sizeof(char16_t)));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_no_buf_2(buffer ? 1 : 0)) {
#else
  if (!buffer) {
#endif
    MOZ_CRASH("Out of memory.");
  }
  char16_t* data = reinterpret_cast<char16_t*>(buffer->Data());
  ConvertAsciitoUtf16(mozilla::Span(aLiteral, length),
                      mozilla::Span(data, length));
  data[length] = 0;
  return nsHtml5String(reinterpret_cast<uintptr_t>(buffer.forget().take()) |
                       eStringBuffer);
}

// static
nsHtml5String nsHtml5String::FromString(const nsAString& aString) {
  auto length = aString.Length();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_zero_len_3(length ? 1 : 0)) {
#else
  if (!length) {
#endif
    return nsHtml5String(eEmpty);
  }
  if (StringBuffer* buffer = aString.GetStringBuffer()) {
    if (length == buffer->StorageSize() / sizeof(char16_t) - 1) {
      buffer->AddRef();
      return nsHtml5String(reinterpret_cast<uintptr_t>(buffer) | eStringBuffer);
    }
  }
  RefPtr<StringBuffer> buffer =
      StringBuffer::Alloc((length + 1) * sizeof(char16_t));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_h5str_no_buf_3(buffer ? 1 : 0)) {
#else
  if (!buffer) {
#endif
    MOZ_CRASH("Out of memory.");
  }
  char16_t* data = reinterpret_cast<char16_t*>(buffer->Data());
  memcpy(data, aString.BeginReading(), length * sizeof(char16_t));
  data[length] = 0;
  return nsHtml5String(reinterpret_cast<uintptr_t>(buffer.forget().take()) |
                       eStringBuffer);
}

// static
nsHtml5String nsHtml5String::FromAtom(already_AddRefed<nsAtom> aAtom) {
  return nsHtml5String(reinterpret_cast<uintptr_t>(aAtom.take()) | eAtom);
}

// static
nsHtml5String nsHtml5String::FromStaticAtom(nsStaticAtom* aAtom) {
  nsAtom* atom = aAtom;
  return nsHtml5String(reinterpret_cast<uintptr_t>(atom) | eAtom);
}

// static
nsHtml5String nsHtml5String::EmptyString() { return nsHtml5String(eEmpty); }
