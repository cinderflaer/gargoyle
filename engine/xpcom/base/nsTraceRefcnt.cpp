/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsTraceRefcnt.h"

#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

#include <math.h>

#include "CodeAddressService.h"
#include "base/process_util.h"
#include "mozilla/Attributes.h"
#include "mozilla/AutoRestore.h"
#include "mozilla/CycleCollectedJSContext.h"
#include "mozilla/IntegerPrintfMacros.h"
#include "mozilla/Path.h"
#include "mozilla/Sprintf.h"
#include "mozilla/StackWalk.h"
#include "mozilla/StaticPtr.h"
#include "nsCRT.h"
#include "nsClassHashtable.h"
#include "nsContentUtils.h"
#include "nsHashKeys.h"
#include "nsISupports.h"
#include "nsPrintfCString.h"
#include "nsTArray.h"
#include "nsTHashtable.h"
#include "nsThreadUtils.h"
#include "nsXPCOMPrivate.h"
#include "nsXULAppAPI.h"
#include "nscore.h"
#include "prenv.h"
#include "prlink.h"
#ifdef XP_WIN
#  include <io.h>
#  include <process.h>
#  define getpid _getpid
#else
#  include <unistd.h>
#endif

#include <vector>

#include "mozilla/AutoRestore.h"
#include "mozilla/BlockingResourceBase.h"
#include "mozilla/PoisonIOInterposer.h"
#include "mozilla/UniquePtr.h"

#ifdef HAVE_DLFCN_H
#  include <dlfcn.h>
#endif

#ifdef MOZ_DMD
#  include "nsMemoryInfoDumper.h"
#endif

// dynamic_cast<void*> is not supported on Windows without RTTI.
#ifndef _WIN32
#  define HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
#endif

////////////////////////////////////////////////////////////////////////////////

#include "prthread.h"

class MOZ_CAPABILITY("mutex") TraceLogMutex
    : private mozilla::detail::MutexImpl {
 public:
  explicit TraceLogMutex() = default;

 private:
  friend class AutoTraceLogLock;

  void Lock() MOZ_CAPABILITY_ACQUIRE() { ::mozilla::detail::MutexImpl::lock(); }
  void Unlock() MOZ_CAPABILITY_RELEASE() {
    ::mozilla::detail::MutexImpl::unlock();
  }
};

MOZ_GLOBINIT static TraceLogMutex gTraceLog;

class MOZ_RAII AutoTraceLogLock {
 public:
  explicit AutoTraceLogLock(TraceLogMutex& aMutex) : mMutex(aMutex) {
    mMutex.Lock();
  }

  AutoTraceLogLock(const AutoTraceLogLock&) = delete;
  AutoTraceLogLock& operator=(const AutoTraceLogLock&) = delete;
  AutoTraceLogLock(AutoTraceLogLock&&) = delete;
  AutoTraceLogLock& operator=(AutoTraceLogLock&&) = delete;

  ~AutoTraceLogLock() { mMutex.Unlock(); }

 private:
  TraceLogMutex& mMutex;
};

class BloatEntry;
struct SerialNumberRecord;

using mozilla::AutoRestore;
using mozilla::CodeAddressService;
using mozilla::CycleCollectedJSContext;
using mozilla::StaticAutoPtr;

using BloatHash = nsClassHashtable<nsDepCharHashKey, BloatEntry>;
using CharPtrSet = nsTHashtable<nsCharPtrHashKey>;
using IntPtrSet = nsTHashtable<IntPtrHashKey>;
using SerialHash = nsClassHashtable<nsVoidPtrHashKey, SerialNumberRecord>;

static StaticAutoPtr<BloatHash> gBloatView;
static StaticAutoPtr<CharPtrSet> gTypesToLog;
static StaticAutoPtr<IntPtrSet> gObjectsToLog;
static StaticAutoPtr<SerialHash> gSerialNumbers;

static intptr_t gNextSerialNumber;
#ifdef DEBUG
static bool gDumpedStatistics = false;
#endif
static bool gLogJSStacks = false;

// By default, debug builds only do bloat logging. Bloat logging
// only tries to record when an object is created or destroyed, so we
// optimize the common case in NS_LogAddRef and NS_LogRelease where
// only bloat logging is enabled and no logging needs to be done.
enum LoggingType { NoLogging, OnlyBloatLogging, FullLogging };

static LoggingType gLogging;

static bool gLogLeaksOnly;

#define BAD_TLS_INDEX ((unsigned)-1)

// if gActivityTLS == BAD_TLS_INDEX, then we're
// unitialized... otherwise this points to a NSPR TLS thread index
// indicating whether addref activity is legal. If the PTR_TO_INT32 is 0 then
// activity is ok, otherwise not!
static unsigned gActivityTLS = BAD_TLS_INDEX;

static bool gInitialized;
static nsrefcnt gInitCount;

static FILE* gBloatLog = nullptr;
static FILE* gRefcntsLog = nullptr;
static FILE* gAllocLog = nullptr;
static FILE* gCOMPtrLog = nullptr;

static void WalkTheStackSavingLocations(std::vector<void*>& aLocations,
                                        const void* aFirstFramePC);

struct SerialNumberRecord {
#ifdef MOZ_FIREBLOOD_GECKO
  SerialNumberRecord()
      : serialNumber(static_cast<intptr_t>(
            gNextSerialNumber = fb_xpcom_trc_next_serial(gNextSerialNumber))),
        refCount(0),
        COMPtrCount(0) {}
#else
  SerialNumberRecord()
      : serialNumber(++gNextSerialNumber), refCount(0), COMPtrCount(0) {}
#endif

  intptr_t serialNumber;
  int32_t refCount;
  int32_t COMPtrCount;
  // We use std:: classes here rather than the XPCOM equivalents because the
  // XPCOM equivalents do leak-checking, and if you try to leak-check while
  // leak-checking, you're gonna have a bad time.
  std::vector<void*> allocationStack;
  mozilla::UniquePtr<char[]> jsStack;

  void SaveJSStack() {
    // If this thread isn't running JS, there's nothing to do.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_trc_has_cc_ctx(CycleCollectedJSContext::Get() ? 1u : 0u) ==
        0u) {
      return;
    }

    if (fb_xpcom_trc_is_cu_init(nsContentUtils::IsInitialized() ? 1u : 0u) ==
        0u) {
      return;
    }

    JSContext* cx = nsContentUtils::GetCurrentJSContext();
    if (fb_xpcom_trc_has_cx(cx ? 1u : 0u) == 0u) {
      return;
    }
#else
    if (!CycleCollectedJSContext::Get()) {
      return;
    }

    if (!nsContentUtils::IsInitialized()) {
      return;
    }

    JSContext* cx = nsContentUtils::GetCurrentJSContext();
    if (!cx) {
      return;
    }
#endif

    JS::UniqueChars chars = xpc_PrintJSStack(cx,
                                             /*showArgs=*/false,
                                             /*showLocals=*/false,
                                             /*showThisProps=*/false);
    size_t len = strlen(chars.get());
    jsStack = std::make_unique<char[]>(len + 1);
    memcpy(jsStack.get(), chars.get(), len + 1);
  }
};

struct nsTraceRefcntStats {
  uint64_t mCreates;
  uint64_t mDestroys;

  bool HaveLeaks() const {
#ifdef MOZ_FIREBLOOD_GECKO
    return fb_xpcom_trc_have_leaks(mCreates, mDestroys) != 0u;
#else
    return mCreates != mDestroys;
#endif
  }

  void Clear() {
    mCreates = 0;
    mDestroys = 0;
  }

  int64_t NumLeaked() const {
#ifdef MOZ_FIREBLOOD_GECKO
    return fb_xpcom_trc_num_leaked(mCreates, mDestroys);
#else
    return (int64_t)(mCreates - mDestroys);
#endif
  }
};

#ifdef DEBUG
static void AssertActivityIsLegal(const char* aType, const char* aAction) {
  if (gActivityTLS == BAD_TLS_INDEX || PR_GetThreadPrivate(gActivityTLS)) {
    char buf[1024];
    SprintfLiteral(buf, "XPCOM object %s %s from static ctor/dtor", aType,
                   aAction);

    if (PR_GetEnv("MOZ_FATAL_STATIC_XPCOM_CTORS_DTORS")) {
      MOZ_CRASH_UNSAFE_PRINTF("%s", buf);
    } else {
      NS_WARNING(buf);
    }
  }
}
#  define ASSERT_ACTIVITY_IS_LEGAL(type_, action_) \
    do {                                           \
      AssertActivityIsLegal(type_, action_);       \
    } while (0)
#else
#  define ASSERT_ACTIVITY_IS_LEGAL(type_, action_) \
    do {                                           \
    } while (0)
#endif  // DEBUG

////////////////////////////////////////////////////////////////////////////////

mozilla::StaticAutoPtr<CodeAddressService<>> gCodeAddressService;

////////////////////////////////////////////////////////////////////////////////

class BloatEntry {
 public:
  BloatEntry(const char* aClassName, uint32_t aClassSize)
      : mClassSize(aClassSize), mStats() {
    MOZ_ASSERT(strlen(aClassName) > 0, "BloatEntry name must be non-empty");
    mClassName = aClassName;
    mStats.Clear();
    mTotalLeaked = 0;
  }

  ~BloatEntry() = default;

  uint32_t GetClassSize() { return (uint32_t)mClassSize; }
  const char* GetClassName() { return mClassName; }

  void Ctor() { mStats.mCreates++; }

  void Dtor() { mStats.mDestroys++; }

  void Total(BloatEntry* aTotal) {
#ifdef MOZ_FIREBLOOD_GECKO
    aTotal->mStats.mCreates =
        fb_xpcom_tr2_add_stat_count(aTotal->mStats.mCreates, mStats.mCreates);
    aTotal->mStats.mDestroys =
        fb_xpcom_tr2_add_stat_count(aTotal->mStats.mDestroys, mStats.mDestroys);
#else
    aTotal->mStats.mCreates += mStats.mCreates;
    aTotal->mStats.mDestroys += mStats.mDestroys;
#endif
    aTotal->mClassSize +=
        mClassSize * mStats.mCreates;  // adjust for average in DumpTotal
    aTotal->mTotalLeaked += mClassSize * mStats.NumLeaked();
  }

  void DumpTotal(FILE* aOut) {
    mClassSize /= mStats.mCreates;
    Dump(-1, aOut);
  }

  bool PrintDumpHeader(FILE* aOut, const char* aMsg) {
    fprintf(aOut, "\n== BloatView: %s, %s process %d\n", aMsg,
            XRE_GetProcessTypeString(), getpid());
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr2_skip_dump_header(
            gLogLeaksOnly ? 1u : 0u,
            mStats.HaveLeaks() ? 1u : 0u) != 0u) {
#else
    if (gLogLeaksOnly && !mStats.HaveLeaks()) {
#endif
      return false;
    }

    // clang-format off
    fprintf(aOut,
            "\n" \
            "     |<----------------Class--------------->|<-----Bytes------>|<----Objects---->|\n" \
            "     |                                      | Per-Inst   Leaked|   Total      Rem|\n");
    // clang-format on

    this->DumpTotal(aOut);

    return true;
  }

  void Dump(int aIndex, FILE* aOut) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr2_skip_dump_header(
            gLogLeaksOnly ? 1u : 0u,
            mStats.HaveLeaks() ? 1u : 0u) != 0u) {
      return;
    }

    if (fb_xpcom_tr2_should_dump_entry(
            mStats.HaveLeaks() ? 1u : 0u,
            mStats.mCreates) != 0u) {
      fprintf(aOut,
              "%4d |%-38.38s| %8d %8" PRId64 "|%8" PRIu64 " %8" PRId64 "|\n",
              aIndex + 1, mClassName, GetClassSize(),
              fb_xpcom_tr2_total_leaked_bytes(
                  nsCRT::strcmp(mClassName, "TOTAL") == 0 ? 1u : 0u,
                  mTotalLeaked,
                  mStats.NumLeaked(),
                  GetClassSize()),
              mStats.mCreates, mStats.NumLeaked());
    }
#else
    if (gLogLeaksOnly && !mStats.HaveLeaks()) {
      return;
    }

    if (mStats.HaveLeaks() || mStats.mCreates != 0) {
      fprintf(aOut,
              "%4d |%-38.38s| %8d %8" PRId64 "|%8" PRIu64 " %8" PRId64 "|\n",
              aIndex + 1, mClassName, GetClassSize(),
              nsCRT::strcmp(mClassName, "TOTAL")
                  ? (mStats.NumLeaked() * GetClassSize())
                  : mTotalLeaked,
              mStats.mCreates, mStats.NumLeaked());
    }
#endif
  }

 protected:
  const char* mClassName;
  // mClassSize is stored as a double because of the way we compute the avg
  // class size for total bloat.
  double mClassSize;
  // mTotalLeaked is only used for the TOTAL entry.
  int64_t mTotalLeaked;
  nsTraceRefcntStats mStats;
};

static void EnsureBloatView() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc_no_bloat(gBloatView ? 1 : 0)) {
#else
  if (!gBloatView) {
#endif
    gBloatView = new BloatHash(256);
  }
}

static BloatEntry* GetBloatEntry(const char* aTypeName,
                                 uint32_t aInstanceSize) {
  EnsureBloatView();
  BloatEntry* entry = gBloatView->Get(aTypeName);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr2_need_new_bloat(entry ? 1u : 0u, aInstanceSize) != 0u) {
#else
  if (!entry && aInstanceSize > 0) {
#endif
    entry = gBloatView
                ->InsertOrUpdate(aTypeName, std::make_unique<BloatEntry>(
                                                aTypeName, aInstanceSize))
                .get();
  } else {
    MOZ_ASSERT(
        aInstanceSize == 0 || entry->GetClassSize() == aInstanceSize,
        "Mismatched sizes were recorded in the memory leak logging table. "
        "The usual cause of this is having a templated class that uses "
        "MOZ_COUNT_{C,D}TOR in the constructor or destructor, respectively. "
        "As a workaround, the MOZ_COUNT_{C,D}TOR calls can be moved to a "
        "non-templated base class. Another possible cause is a runnable with "
        "an mName that matches another refcounted class, or two refcounted "
        "classes with the same class name in different C++ namespaces.");
  }
  return entry;
}

static void DumpSerialNumbers(const SerialHash::ConstIterator& aHashEntry,
                              FILE* aFd, bool aDumpAsStringBuffer) {
  SerialNumberRecord* record = aHashEntry.UserData();
  auto* outputFile = aFd;
#ifdef HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
  fprintf(outputFile, "%" PRIdPTR " @%p (%d references; %d from COMPtrs)\n",
          record->serialNumber, aHashEntry.Key(), record->refCount,
          record->COMPtrCount);
#else
  fprintf(outputFile, "%" PRIdPTR " @%p (%d references)\n",
          record->serialNumber, aHashEntry.Key(), record->refCount);
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_dump_as_strbuf(aDumpAsStringBuffer ? 1u : 0u) != 0u) {
#else
  if (aDumpAsStringBuffer) {
#endif
    // This output will be wrong if the StringBuffer was used to
    // store a char16_t string.
    auto* buffer = static_cast<const mozilla::StringBuffer*>(aHashEntry.Key());
    nsDependentCString bufferString(static_cast<char*>(buffer->Data()));
    fprintf(
        outputFile,
        "Contents of leaked mozilla::StringBuffer with storage size %d as a "
        "char*: %s\n",
        buffer->StorageSize(), bufferString.get());
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_has_alloc_stack(record->allocationStack.empty() ? 1u : 0u) !=
      0u) {
    static const size_t bufLen = fb_xpcom_tr4_buf_cap();
#else
  if (!record->allocationStack.empty()) {
    static const size_t bufLen = 1024;
#endif
    char buf[bufLen];
    fprintf(outputFile, "allocation stack:\n");
    for (size_t i = 0, length = record->allocationStack.size(); i < length;
         ++i) {
      gCodeAddressService->GetLocation(i, record->allocationStack[i], buf,
                                       bufLen);
      fprintf(outputFile, "%s\n", buf);
    }
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_log_js_stacks(gLogJSStacks ? 1u : 0u) != 0u) {
    if (fb_xpcom_tr4_has_js_stack(record->jsStack ? 1u : 0u) != 0u) {
#else
  if (gLogJSStacks) {
    if (record->jsStack) {
#endif
      fprintf(outputFile, "JS allocation stack:\n%s\n", record->jsStack.get());
    } else {
      fprintf(outputFile, "There is no JS context on the stack.\n");
    }
  }
}

template <>
class nsDefaultComparator<BloatEntry*, BloatEntry*> {
 public:
  bool Equals(BloatEntry* const& aEntry1, BloatEntry* const& aEntry2) const {
#ifdef MOZ_FIREBLOOD_GECKO
    return fb_xpcom_tr4_is_strcmp_eq(
               strcmp(aEntry1->GetClassName(), aEntry2->GetClassName())) != 0u;
#else
    return strcmp(aEntry1->GetClassName(), aEntry2->GetClassName()) == 0;
#endif
  }
  bool LessThan(BloatEntry* const& aEntry1, BloatEntry* const& aEntry2) const {
#ifdef MOZ_FIREBLOOD_GECKO
    return fb_xpcom_tr4_is_strcmp_lt(
               strcmp(aEntry1->GetClassName(), aEntry2->GetClassName())) != 0u;
#else
    return strcmp(aEntry1->GetClassName(), aEntry2->GetClassName()) < 0;
#endif
  }
};

nsresult nsTraceRefcnt::DumpStatistics() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr2_dump_missing(gBloatLog ? 1u : 0u, gBloatView ? 1u : 0u) != 0u) {
#else
  if (!gBloatLog || !gBloatView) {
#endif
    return NS_ERROR_FAILURE;
  }

  AutoTraceLogLock lock(gTraceLog);

#ifdef DEBUG
  MOZ_ASSERT(!gDumpedStatistics,
             "Calling DumpStatistics more than once may result in "
             "bogus positive or negative leaks being reported");
  gDumpedStatistics = true;
#endif

  // Don't try to log while we hold the lock, we'd deadlock.
  AutoRestore<LoggingType> saveLogging(gLogging);
  gLogging = NoLogging;

  BloatEntry total("TOTAL", 0);
  for (const auto& data : gBloatView->Values()) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr2_is_not_total(
            nsCRT::strcmp(data->GetClassName(), "TOTAL")) != 0u) {
#else
    if (nsCRT::strcmp(data->GetClassName(), "TOTAL") != 0) {
#endif
      data->Total(&total);
    }
  }

  const char* msg;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_log_leaks_only(gLogLeaksOnly ? 1u : 0u) != 0u) {
#else
  if (gLogLeaksOnly) {
#endif
    msg = "ALL (cumulative) LEAK STATISTICS";
  } else {
    msg = "ALL (cumulative) LEAK AND BLOAT STATISTICS";
  }
  const bool leaked = total.PrintDumpHeader(gBloatLog, msg);

  nsTArray<BloatEntry*> entries(gBloatView->Count());
  for (const auto& data : gBloatView->Values()) {
    entries.AppendElement(data.get());
  }

  const uint32_t count = entries.Length();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr2_should_dump_sorted(gLogLeaksOnly ? 1u : 0u,
                                      leaked ? 1u : 0u) != 0u) {
#else
  if (!gLogLeaksOnly || leaked) {
#endif
    // Sort the entries alphabetically by classname.
    entries.Sort();

    for (uint32_t i = 0; i < count; ++i) {
      BloatEntry* entry = entries[i];
      entry->Dump(i, gBloatLog);
    }

    fprintf(gBloatLog, "\n");
  }

  fprintf(gBloatLog, "nsTraceRefcnt::DumpStatistics: %d entries\n", count);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_has_serial_nums(gSerialNumbers ? 1u : 0u) != 0u) {
#else
  if (gSerialNumbers) {
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    bool onlyLoggingStringBuffers =
        fb_xpcom_tr2_only_string_buf(
            gTypesToLog ? 1u : 0u,
            gTypesToLog ? static_cast<uint32_t>(gTypesToLog->Count()) : 0u,
            (gTypesToLog && gTypesToLog->Contains("StringBuffer")) ? 1u : 0u) != 0u;
#else
    bool onlyLoggingStringBuffers = gTypesToLog && gTypesToLog->Count() == 1 &&
                                    gTypesToLog->Contains("StringBuffer");
#endif

    fprintf(gBloatLog, "\nSerial Numbers of Leaked Objects:\n");
#ifdef MOZ_FIREBLOOD_GECKO
    for (auto iter = gSerialNumbers->ConstIter();
         fb_xpcom_tr4_iter_done(iter.Done() ? 1u : 0u) == 0u; iter.Next()) {
#else
    for (auto iter = gSerialNumbers->ConstIter(); !iter.Done(); iter.Next()) {
#endif
      DumpSerialNumbers(iter, gBloatLog, onlyLoggingStringBuffers);
    }
  }

  return NS_OK;
}

void nsTraceRefcnt::ResetStatistics() {
  AutoTraceLogLock lock(gTraceLog);
  gBloatView = nullptr;
}

static intptr_t GetSerialNumber(void* aPtr, bool aCreate, void* aFirstFramePC) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_not_creating_sn(aCreate ? 1u : 0u) != 0u) {
    auto record = gSerialNumbers->Get(aPtr);
    return fb_xpcom_tr4_has_sn_record(record ? 1u : 0u) != 0u
               ? record->serialNumber
               : 0;
  }

  gSerialNumbers->WithEntryHandle(aPtr, [aFirstFramePC](auto&& entry) {
    if (fb_xpcom_tr4_entry_exists(entry ? 1u : 0u) != 0u) {
#else
  if (!aCreate) {
    auto record = gSerialNumbers->Get(aPtr);
    return record ? record->serialNumber : 0;
  }

  gSerialNumbers->WithEntryHandle(aPtr, [aFirstFramePC](auto&& entry) {
    if (entry) {
#endif
      MOZ_CRASH(
          "If an object already has a serial number, we should be destroying "
          "it.");
    }

    auto& record = entry.Insert(std::make_unique<SerialNumberRecord>());
    WalkTheStackSavingLocations(record->allocationStack, aFirstFramePC);
    if (gLogJSStacks) {
      record->SaveJSStack();
    }
  });
  return gNextSerialNumber;
}

static void RecycleSerialNumberPtr(void* aPtr) { gSerialNumbers->Remove(aPtr); }

static bool LogThisObj(intptr_t aSerialNumber) {
  return gObjectsToLog->Contains(aSerialNumber);
}

using EnvCharType = mozilla::filesystem::Path::value_type;

static bool InitLog(const EnvCharType* aEnvVar, const char* aMsg,
                    FILE** aResult, const char* aProcType) {
#ifdef XP_WIN
  // This is gross, I know.
  const wchar_t* envvar = reinterpret_cast<const wchar_t*>(aEnvVar);
  const char16_t* value = reinterpret_cast<const char16_t*>(::_wgetenv(envvar));
#  define ENVVAR_PRINTF "%S"
#else
  const char* envvar = aEnvVar;
  const char* value = ::getenv(aEnvVar);
#  define ENVVAR_PRINTF "%s"
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr4_has_env_val(value ? 1u : 0u) != 0u) {
    nsTDependentString<EnvCharType> fname(value);
    if (fb_xpcom_tr4_is_stdout_val(fname.EqualsLiteral("1") ? 1u : 0u) != 0u) {
#else
  if (value) {
    nsTDependentString<EnvCharType> fname(value);
    if (fname.EqualsLiteral("1")) {
#endif
      *aResult = stdout;
      fprintf(stdout, "### " ENVVAR_PRINTF " defined -- logging %s to stdout\n",
              envvar, aMsg);
      return true;
    }
    if (fname.EqualsLiteral("2")) {
      *aResult = stderr;
      fprintf(stdout, "### " ENVVAR_PRINTF " defined -- logging %s to stderr\n",
              envvar, aMsg);
      return true;
    }
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_trc_not_parent(XRE_IsParentProcess() ? 1 : 0)) {
#else
    if (!XRE_IsParentProcess()) {
#endif
      nsTString<EnvCharType> extension;
      extension.AssignLiteral(".log");
      bool hasLogExtension = StringEndsWith(fname, extension);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_tr3_has_log_ext(hasLogExtension ? 1u : 0u) != 0u) {
#else
      if (hasLogExtension) {
#endif
        fname.Cut(fname.Length() - 4, 4);
      }
      fname.Append('_');
      fname.AppendASCII(aProcType);
      fname.AppendLiteral("_pid");
      fname.AppendInt((uint32_t)getpid());
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_xpcom_tr3_has_log_ext(hasLogExtension ? 1u : 0u) != 0u) {
#else
      if (hasLogExtension) {
#endif
        fname.AppendLiteral(".log");
      }
    }
#ifdef XP_WIN
    FILE* stream = ::_wfopen(fname.get(), L"wN");
    const wchar_t* fp = (const wchar_t*)fname.get();
#else
    FILE* stream = ::fopen(fname.get(), "w");
    const char* fp = fname.get();
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr3_has_stream(stream ? 1u : 0u) != 0u) {
#else
    if (stream) {
#endif
      MozillaRegisterDebugFD(fileno(stream));
      *aResult = stream;
      fprintf(stderr,
              "### " ENVVAR_PRINTF " defined -- logging %s to " ENVVAR_PRINTF
              "\n",
              envvar, aMsg, fp);

      return true;
    }

    fprintf(stderr,
            "### " ENVVAR_PRINTF
            " defined -- unable to log %s to " ENVVAR_PRINTF "\n",
            envvar, aMsg, fp);
    MOZ_ASSERT(false, "Tried and failed to create an XPCOM log");

#undef ENVVAR_PRINTF
  }
  return false;
}

static void maybeUnregisterAndCloseFile(FILE*& aFile) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr3_need_close(aFile ? 1u : 0u) == 0u) {
#else
  if (!aFile) {
#endif
    return;
  }

  MozillaUnRegisterDebugFILE(aFile);
  fclose(aFile);
  aFile = nullptr;
}

static void DoInitTraceLog(const char* aProcType) {
#ifdef XP_WIN
#  define ENVVAR(x) u"" x
#else
#  define ENVVAR(x) x
#endif

  bool defined = InitLog(ENVVAR("XPCOM_MEM_BLOAT_LOG"), "bloat/leaks",
                         &gBloatLog, aProcType);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr3_is_leaks_only(defined ? 1u : 0u) != 0u) {
    gLogLeaksOnly =
        InitLog(ENVVAR("XPCOM_MEM_LEAK_LOG"), "leaks", &gBloatLog, aProcType);
  }
  if (fb_xpcom_tr3_ensure_bloat(defined ? 1u : 0u,
                                gLogLeaksOnly ? 1u : 0u) != 0u) {
#else
  if (!defined) {
    gLogLeaksOnly =
        InitLog(ENVVAR("XPCOM_MEM_LEAK_LOG"), "leaks", &gBloatLog, aProcType);
  }
  if (defined || gLogLeaksOnly) {
#endif
    // Use the same bloat view, if there is one, to keep it consistent
    // between the fork server and content processes.
    EnsureBloatView();
  } else if (gBloatView) {
    nsTraceRefcnt::ResetStatistics();
  }

  InitLog(ENVVAR("XPCOM_MEM_REFCNT_LOG"), "refcounts", &gRefcntsLog, aProcType);

  InitLog(ENVVAR("XPCOM_MEM_ALLOC_LOG"), "new/delete", &gAllocLog, aProcType);

  const char* classes = getenv("XPCOM_MEM_LOG_CLASSES");

#ifdef HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
  if (classes) {
    InitLog(ENVVAR("XPCOM_MEM_COMPTR_LOG"), "nsCOMPtr", &gCOMPtrLog, aProcType);
  } else {
    if (getenv("XPCOM_MEM_COMPTR_LOG")) {
      fprintf(stdout,
              "### XPCOM_MEM_COMPTR_LOG defined -- "
              "but XPCOM_MEM_LOG_CLASSES is not defined\n");
    }
  }
#else
  const char* comptr_log = getenv("XPCOM_MEM_COMPTR_LOG");
  if (comptr_log) {
    fprintf(stdout,
            "### XPCOM_MEM_COMPTR_LOG defined -- "
            "but it will not work without dynamic_cast\n");
  }
#endif  // HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR

#undef ENVVAR

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr3_has_classes_env(classes ? 1u : 0u) != 0u) {
    // if XPCOM_MEM_LOG_CLASSES was set to some value, the value is interpreted
    // as a list of class names to track
    //
    // Use the same |gTypesToLog| and |gSerialNumbers| to keep them
    // consistent through the fork server and content processes.
    // Without this, counters will be incorrect.
    if (!gTypesToLog) {
      gTypesToLog = new CharPtrSet(256);
    }

    fprintf(stdout,
            "### XPCOM_MEM_LOG_CLASSES defined -- "
            "only logging these classes: ");
    const char* cp = classes;
    for (;;) {
      char* cm = (char*)strchr(cp, ',');
      if (fb_xpcom_tr3_has_comma(cm ? 1u : 0u) != 0u) {
        *cm = '\0';
      }
      if (fb_xpcom_tr3_no_types_entry(gTypesToLog->Contains(cp) ? 1u : 0u) != 0u) {
        gTypesToLog->PutEntry(cp);
      }
      fprintf(stdout, "%s ", cp);
      if (fb_xpcom_tr3_has_comma(cm ? 1u : 0u) == 0u) {
        break;
      }
      *cm = ',';
      cp = cm + 1;
    }
#else
  if (classes) {
    // if XPCOM_MEM_LOG_CLASSES was set to some value, the value is interpreted
    // as a list of class names to track
    //
    // Use the same |gTypesToLog| and |gSerialNumbers| to keep them
    // consistent through the fork server and content processes.
    // Without this, counters will be incorrect.
    if (!gTypesToLog) {
      gTypesToLog = new CharPtrSet(256);
    }

    fprintf(stdout,
            "### XPCOM_MEM_LOG_CLASSES defined -- "
            "only logging these classes: ");
    const char* cp = classes;
    for (;;) {
      char* cm = (char*)strchr(cp, ',');
      if (cm) {
        *cm = '\0';
      }
      if (!gTypesToLog->Contains(cp)) {
        gTypesToLog->PutEntry(cp);
      }
      fprintf(stdout, "%s ", cp);
      if (!cm) {
        break;
      }
      *cm = ',';
      cp = cm + 1;
    }
#endif
    fprintf(stdout, "\n");

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_trc_no_serials(gSerialNumbers ? 1 : 0)) {
#else
    if (!gSerialNumbers) {
#endif
      gSerialNumbers = new SerialHash(256);
    }
  } else {
    gTypesToLog = nullptr;
    gSerialNumbers = nullptr;
  }

  const char* objects = getenv("XPCOM_MEM_LOG_OBJECTS");
  if (objects) {
    gObjectsToLog = new IntPtrSet(256);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr3_has_any_log(gRefcntsLog ? 1u : 0u,
                                 gAllocLog ? 1u : 0u,
                                 gCOMPtrLog ? 1u : 0u) == 0u) {
#else
    if (!(gRefcntsLog || gAllocLog || gCOMPtrLog)) {
#endif
      fprintf(stdout,
              "### XPCOM_MEM_LOG_OBJECTS defined -- "
              "but none of XPCOM_MEM_(REFCNT|ALLOC|COMPTR)_LOG is defined\n");
    } else {
      fprintf(stdout,
              "### XPCOM_MEM_LOG_OBJECTS defined -- "
              "only logging these objects: ");
      const char* cp = objects;
      for (;;) {
        char* cm = (char*)strchr(cp, ',');
        if (cm) {
          *cm = '\0';
        }
        intptr_t top = 0;
        intptr_t bottom = 0;
        while (*cp) {
#ifdef MOZ_FIREBLOOD_GECKO
          if (fb_xpcom_tr3_is_dash_char(static_cast<uint8_t>(*cp)) != 0u) {
            bottom = top;
            top = 0;
            ++cp;
          }
          top = static_cast<intptr_t>(
              fb_xpcom_tr3_range_step(static_cast<int64_t>(top),
                                      static_cast<uint8_t>(*cp)));
          ++cp;
#else
          if (*cp == '-') {
            bottom = top;
            top = 0;
            ++cp;
          }
          top *= 10;
          top += *cp - '0';
          ++cp;
#endif
        }
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_xpcom_trc_no_bottom(bottom ? 1 : 0)) {
#else
        if (!bottom) {
#endif
          bottom = top;
        }
        for (intptr_t serialno = bottom; serialno <= top; serialno++) {
          gObjectsToLog->PutEntry(serialno);
          fprintf(stdout, "%" PRIdPTR " ", serialno);
        }
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_xpcom_trc_no_cm(cm ? 1 : 0)) {
#else
        if (!cm) {
#endif
          break;
        }
        *cm = ',';
        cp = cm + 1;
      }
      fprintf(stdout, "\n");
    }
  }

  if (getenv("XPCOM_MEM_LOG_JS_STACK")) {
    fprintf(stdout, "### XPCOM_MEM_LOG_JS_STACK defined\n");
    gLogJSStacks = true;
  }

  if (gBloatLog) {
    gLogging = OnlyBloatLogging;
  }

  if (gRefcntsLog || gAllocLog || gCOMPtrLog) {
    gLogging = FullLogging;
  }
}

static void InitTraceLog() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_is_inited(gInitialized ? 1u : 0u) != 0u) {
#else
  if (gInitialized) {
#endif
    return;
  }
  gInitialized = true;

  DoInitTraceLog(XRE_GetProcessTypeString());
}

void nsTraceRefcnt::EarlyInit() { InitTraceLog(); }

extern "C" {

static void EnsureWrite(FILE* aStream, const char* aBuf, size_t aLen) {
#ifdef XP_WIN
  int fd = _fileno(aStream);
#else
  int fd = fileno(aStream);
#endif
#ifdef MOZ_FIREBLOOD_GECKO
  while (fb_xpcom_tr5_has_len(static_cast<uint64_t>(aLen)) != 0u) {
#else
  while (aLen > 0) {
#endif
#ifdef XP_WIN
    auto written = _write(fd, aBuf, aLen);
#else
    auto written = write(fd, aBuf, aLen);
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr5_write_loop_done(static_cast<int64_t>(written),
                                     static_cast<uint64_t>(aLen)) != 0u) {
#else
    if (written <= 0 || size_t(written) > aLen) {
#endif
      break;
    }
    aBuf += written;
    aLen -= written;
  }
}

static void PrintStackFrameCached(uint32_t aFrameNumber, void* aPC, void* aSP,
                                  void* aClosure) {
  auto stream = static_cast<FILE*>(aClosure);
  static const int buflen = 1024;
  char buf[buflen + 5] = "    ";  // 5 for leading "    " and trailing '\n'
  int len =
      gCodeAddressService->GetLocation(aFrameNumber, aPC, buf + 4, buflen);
#ifdef MOZ_FIREBLOOD_GECKO
  len = fb_xpcom_tr5_clamp_frame_len(len, buflen);
#else
  len = std::min(len, buflen + 1 - 2) + 4;
#endif
  buf[len++] = '\n';
  buf[len] = '\0';
  fflush(stream);
  EnsureWrite(stream, buf, len);
}

static void RecordStackFrame(uint32_t /*aFrameNumber*/, void* aPC,
                             void* /*aSP*/, void* aClosure) {
  auto locations = static_cast<std::vector<void*>*>(aClosure);
  locations->push_back(aPC);
}
}

/**
 * This is a variant of |MozWalkTheStack| that uses |CodeAddressService| to
 * cache the results of |NS_DescribeCodeAddress|. If |WalkTheStackCached| is
 * being called frequently, it will be a few orders of magnitude faster than
 * |MozWalkTheStack|. However, the cache uses a lot of memory, which can cause
 * OOM crashes. Therefore, this should only be used for things like refcount
 * logging which walk the stack extremely frequently.
 */
static void WalkTheStackCached(FILE* aStream, const void* aFirstFramePC) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_no_addr_svc(gCodeAddressService ? 1u : 0u) != 0u) {
#else
  if (!gCodeAddressService) {
#endif
    gCodeAddressService = new CodeAddressService<>();
  }
  MozStackWalk(PrintStackFrameCached, aFirstFramePC, /* maxFrames */ 0,
               aStream);
}

static void WalkTheStackSavingLocations(std::vector<void*>& aLocations,
                                        const void* aFirstFramePC) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc_no_cas(gCodeAddressService ? 1 : 0)) {
#else
  if (!gCodeAddressService) {
#endif
    gCodeAddressService = new CodeAddressService<>();
  }
  MozStackWalk(RecordStackFrame, aFirstFramePC, /* maxFrames */ 0, &aLocations);
}

//----------------------------------------------------------------------

EXPORT_XPCOM_API(void)
NS_LogInit() {
  NS_SetMainThread();

#if defined(NS_BUILD_REFCNT_LOGGING)
  mozilla::detail::RefCountLogger::SetLeakCheckingFunctions(NS_LogAddRef,
                                                            NS_LogRelease);
#endif

  // FIXME: This is called multiple times, we should probably not allow that.
  if (++gInitCount) {
    nsTraceRefcnt::SetActivityIsLegal(true);
  }
}

EXPORT_XPCOM_API(void)
NS_LogTerm() { mozilla::LogTerm(); }

#ifdef MOZ_DMD
// If MOZ_DMD_SHUTDOWN_LOG is set, dump a DMD report to a file.
// The value of this environment variable is used as the prefix
// of the file name, so you probably want something like "/tmp/".
// By default, this is run in all processes, but you can record a
// log only for a specific process type by setting MOZ_DMD_LOG_PROCESS
// to the process type you want to log, such as "default" or "tab".
// This method can't use the higher level XPCOM file utilities
// because it is run very late in shutdown to avoid recording
// information about refcount logging entries.
static void LogDMDFile() {
  const char* dmdFilePrefix = PR_GetEnv("MOZ_DMD_SHUTDOWN_LOG");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc_no_dmd_pfx(dmdFilePrefix ? 1 : 0)) {
#else
  if (!dmdFilePrefix) {
#endif
    return;
  }

  const char* logProcessEnv = PR_GetEnv("MOZ_DMD_LOG_PROCESS");
  if (logProcessEnv && !!strcmp(logProcessEnv, XRE_GetProcessTypeString())) {
    return;
  }

  nsPrintfCString fileName("%sdmd-%" PRIPID ".log.gz", dmdFilePrefix,
                           base::GetCurrentProcId());
  FILE* logFile = fopen(fileName.get(), "w");
  if (NS_WARN_IF(!logFile)) {
    return;
  }

  nsMemoryInfoDumper::DumpDMDToFile(logFile);
}
#endif  // MOZ_DMD

namespace mozilla {
void LogTerm() {
  NS_ASSERTION(gInitCount > 0, "NS_LogTerm without matching NS_LogInit");

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_xpcom_tr5_is_init_cnt_zero(--gInitCount) != 0u
#else
      --gInitCount == 0
#endif
  ) {
#ifdef DEBUG
    /* FIXME bug 491977: This is only going to operate on the
     * BlockingResourceBase which is compiled into
     * libxul/libxpcom_core.so. Anyone using external linkage will
     * have their own copy of BlockingResourceBase statics which will
     * not be freed by this method.
     *
     * It sounds like what we really want is to be able to register a
     * callback function to call at XPCOM shutdown.  Note that with
     * this solution, however, we need to guarantee that
     * BlockingResourceBase::Shutdown() runs after all other shutdown
     * functions.
     */
    BlockingResourceBase::Shutdown();
#endif

    if (gInitialized) {
      nsTraceRefcnt::DumpStatistics();
      nsTraceRefcnt::ResetStatistics();
    }
    nsTraceRefcnt::Shutdown();
    nsTraceRefcnt::SetActivityIsLegal(false);
    gActivityTLS = BAD_TLS_INDEX;

#ifdef MOZ_DMD
    LogDMDFile();
#endif
  }
}

}  // namespace mozilla

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogAddRef(void* aPtr, nsrefcnt aRefcnt, const char* aClass,
             uint32_t aClassSize) {
  ASSERT_ACTIVITY_IS_LEGAL(aClass, "addrefed");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc_uninit_1(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_xpcom_tr5_is_no_logging(static_cast<int32_t>(gLogging),
                                 static_cast<int32_t>(NoLogging)) != 0u
#else
      gLogging == NoLogging
#endif
  ) {
    return;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_should_log_addref(static_cast<uint64_t>(aRefcnt),
                                     static_cast<int32_t>(gLogging),
                                     static_cast<int32_t>(FullLogging)) != 0u) {
#else
  if (aRefcnt == 1 || gLogging == FullLogging) {
#endif
    AutoTraceLogLock lock(gTraceLog);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr5_is_refcnt_one(static_cast<uint64_t>(aRefcnt)) != 0u &&
        fb_xpcom_tr5_has_bloat_log(gBloatLog ? 1u : 0u) != 0u) {
      BloatEntry* entry = GetBloatEntry(aClass, aClassSize);
      if (fb_xpcom_tr5_has_entry(entry ? 1u : 0u) != 0u) {
#else
    if (aRefcnt == 1 && gBloatLog) {
      BloatEntry* entry = GetBloatEntry(aClass, aClassSize);
      if (entry) {
#endif
        entry->Ctor();
      }
    }

    // Here's the case where MOZ_COUNT_CTOR was not used,
    // yet we still want to see creation information:

    bool loggingThisType = (!gTypesToLog || gTypesToLog->Contains(aClass));
    intptr_t serialno = 0;
    if (gSerialNumbers && loggingThisType) {
      serialno = GetSerialNumber(aPtr, aRefcnt == 1, CallerPC());
      MOZ_ASSERT(serialno != 0,
                 "Serial number requested for unrecognized pointer!  "
                 "Are you memmoving a refcounted object?");
      auto record = gSerialNumbers->Get(aPtr);
      if (record) {
        ++record->refCount;
      }
    }

    bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));
    if (aRefcnt == 1 && gAllocLog && loggingThisType && loggingThisObject) {
      fprintf(gAllocLog, "\n<%s> %p %" PRIdPTR " Create [thread %p]\n", aClass,
              aPtr, serialno, PR_GetCurrentThread());
      WalkTheStackCached(gAllocLog, CallerPC());
    }

    if (gRefcntsLog && loggingThisType && loggingThisObject) {
      // Can't use MOZ_LOG(), b/c it truncates the line
      fprintf(gRefcntsLog,
              "\n<%s> %p %" PRIuPTR " AddRef %" PRIuPTR " [thread %p]\n",
              aClass, aPtr, serialno, aRefcnt, PR_GetCurrentThread());
      WalkTheStackCached(gRefcntsLog, CallerPC());
      fflush(gRefcntsLog);
    }
  }
}

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogRelease(void* aPtr, nsrefcnt aRefcnt, const char* aClass) {
  ASSERT_ACTIVITY_IS_LEGAL(aClass, "released");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc_uninit_2(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }
  if (gLogging == NoLogging) {
    return;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_should_log_release(static_cast<uint64_t>(aRefcnt),
                                      static_cast<int32_t>(gLogging),
                                      static_cast<int32_t>(FullLogging)) !=
      0u) {
#else
  if (aRefcnt == 0 || gLogging == FullLogging) {
#endif
    AutoTraceLogLock lock(gTraceLog);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_xpcom_tr5_is_refcnt_zero(static_cast<uint64_t>(aRefcnt)) != 0u &&
        fb_xpcom_tr5_has_bloat_log(gBloatLog ? 1u : 0u) != 0u) {
#else
    if (aRefcnt == 0 && gBloatLog) {
#endif
      BloatEntry* entry = GetBloatEntry(aClass, 0);
      if (entry) {
        entry->Dtor();
      }
    }

    bool loggingThisType = (!gTypesToLog || gTypesToLog->Contains(aClass));
    intptr_t serialno = 0;
    if (gSerialNumbers && loggingThisType) {
      serialno = GetSerialNumber(aPtr, false, CallerPC());
      MOZ_ASSERT(serialno != 0,
                 "Serial number requested for unrecognized pointer!  "
                 "Are you memmoving a refcounted object?");
      auto record = gSerialNumbers->Get(aPtr);
      if (record) {
        --record->refCount;
      }
    }

    bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));
    if (gRefcntsLog && loggingThisType && loggingThisObject) {
      // Can't use MOZ_LOG(), b/c it truncates the line
      fprintf(gRefcntsLog,
              "\n<%s> %p %" PRIuPTR " Release %" PRIuPTR " [thread %p]\n",
              aClass, aPtr, serialno, aRefcnt, PR_GetCurrentThread());
      WalkTheStackCached(gRefcntsLog, CallerPC());
      fflush(gRefcntsLog);
    }

    // Here's the case where MOZ_COUNT_DTOR was not used,
    // yet we still want to see deletion information:

    if (aRefcnt == 0 && gAllocLog && loggingThisType && loggingThisObject) {
      fprintf(gAllocLog, "\n<%s> %p %" PRIdPTR " Destroy [thread %p]\n", aClass,
              aPtr, serialno, PR_GetCurrentThread());
      WalkTheStackCached(gAllocLog, CallerPC());
    }

    if (aRefcnt == 0 && gSerialNumbers && loggingThisType) {
      RecycleSerialNumberPtr(aPtr);
    }
  }
}

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogCtor(void* aPtr, const char* aType, uint32_t aInstanceSize) {
  ASSERT_ACTIVITY_IS_LEGAL(aType, "constructed");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc2_uninit_1(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }

  if (gLogging == NoLogging) {
    return;
  }

  AutoTraceLogLock lock(gTraceLog);

  if (gBloatLog) {
    BloatEntry* entry = GetBloatEntry(aType, aInstanceSize);
    if (entry) {
      entry->Ctor();
    }
  }

  bool loggingThisType = (!gTypesToLog || gTypesToLog->Contains(aType));
  intptr_t serialno = 0;
  if (gSerialNumbers && loggingThisType) {
    serialno = GetSerialNumber(aPtr, true, CallerPC());
    MOZ_ASSERT(serialno != 0,
               "GetSerialNumber should never return 0 when passed true");
  }

  bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));
  if (gAllocLog && loggingThisType && loggingThisObject) {
    fprintf(gAllocLog, "\n<%s> %p %" PRIdPTR " Ctor (%d)\n", aType, aPtr,
            serialno, aInstanceSize);
    WalkTheStackCached(gAllocLog, CallerPC());
  }
}

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogDtor(void* aPtr, const char* aType, uint32_t aInstanceSize) {
  ASSERT_ACTIVITY_IS_LEGAL(aType, "destroyed");
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc2_uninit_2(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }

  if (gLogging == NoLogging) {
    return;
  }

  AutoTraceLogLock lock(gTraceLog);

  if (gBloatLog) {
    BloatEntry* entry = GetBloatEntry(aType, aInstanceSize);
    if (entry) {
      entry->Dtor();
    }
  }

  bool loggingThisType = (!gTypesToLog || gTypesToLog->Contains(aType));
  intptr_t serialno = 0;
  if (gSerialNumbers && loggingThisType) {
    serialno = GetSerialNumber(aPtr, false, CallerPC());
    MOZ_ASSERT(serialno != 0,
               "Serial number requested for unrecognized pointer!  "
               "Are you memmoving a MOZ_COUNT_CTOR-tracked object?");
    RecycleSerialNumberPtr(aPtr);
  }

  bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));

  // (If we're on a losing architecture, don't do this because we'll be
  // using LogDeleteXPCOM instead to get file and line numbers.)
  if (gAllocLog && loggingThisType && loggingThisObject) {
    fprintf(gAllocLog, "\n<%s> %p %" PRIdPTR " Dtor (%d)\n", aType, aPtr,
            serialno, aInstanceSize);
    WalkTheStackCached(gAllocLog, CallerPC());
  }
}

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogCOMPtrAddRef(void* aCOMPtr, nsISupports* aObject) {
#ifdef HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
  // Get the most-derived object.
  void* object = dynamic_cast<void*>(aObject);

  // This is a very indirect way of finding out what the class is
  // of the object being logged.  If we're logging a specific type,
  // then
  if (!gTypesToLog || !gSerialNumbers) {
    return;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc2_uninit_3(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }
  if (gLogging == FullLogging) {
    AutoTraceLogLock lock(gTraceLog);

    intptr_t serialno = GetSerialNumber(object, false, CallerPC());
    if (serialno == 0) {
      return;
    }

    auto record = gSerialNumbers->Get(object);
    int32_t count = record ? ++record->COMPtrCount : -1;
    bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));

    if (gCOMPtrLog && loggingThisObject) {
      fprintf(gCOMPtrLog, "\n<?> %p %" PRIdPTR " nsCOMPtrAddRef %d %p\n",
              object, serialno, count, aCOMPtr);
      WalkTheStackCached(gCOMPtrLog, CallerPC());
    }
  }
#endif  // HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
}

EXPORT_XPCOM_API(MOZ_NEVER_INLINE void)
NS_LogCOMPtrRelease(void* aCOMPtr, nsISupports* aObject) {
#ifdef HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
  // Get the most-derived object.
  void* object = dynamic_cast<void*>(aObject);

  // This is a very indirect way of finding out what the class is
  // of the object being logged.  If we're logging a specific type,
  // then
  if (!gTypesToLog || !gSerialNumbers) {
    return;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc2_uninit_4(gInitialized ? 1 : 0)) {
#else
  if (!gInitialized) {
#endif
    InitTraceLog();
  }
  if (gLogging == FullLogging) {
    AutoTraceLogLock lock(gTraceLog);

    intptr_t serialno = GetSerialNumber(object, false, CallerPC());
    if (serialno == 0) {
      return;
    }

    auto record = gSerialNumbers->Get(object);
    int32_t count = record ? --record->COMPtrCount : -1;
    bool loggingThisObject = (!gObjectsToLog || LogThisObj(serialno));

    if (gCOMPtrLog && loggingThisObject) {
      fprintf(gCOMPtrLog, "\n<?> %p %" PRIdPTR " nsCOMPtrRelease %d %p\n",
              object, serialno, count, aCOMPtr);
      WalkTheStackCached(gCOMPtrLog, CallerPC());
    }
  }
#endif  // HAVE_CPP_DYNAMIC_CAST_TO_VOID_PTR
}

static void ClearLogs(bool aKeepCounters) {
  gCodeAddressService = nullptr;
  // These counters from the fork server process will be preserved
  // for the content processes to keep them consistent.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_trc2_no_keep(aKeepCounters ? 1 : 0)) {
#else
  if (!aKeepCounters) {
#endif
    gBloatView = nullptr;
    gTypesToLog = nullptr;
    gSerialNumbers = nullptr;
  }
  gObjectsToLog = nullptr;
  gLogJSStacks = false;
  gLogLeaksOnly = false;
  maybeUnregisterAndCloseFile(gBloatLog);
  maybeUnregisterAndCloseFile(gRefcntsLog);
  maybeUnregisterAndCloseFile(gAllocLog);
  maybeUnregisterAndCloseFile(gCOMPtrLog);
}

void nsTraceRefcnt::Shutdown() { ClearLogs(false); }

void nsTraceRefcnt::SetActivityIsLegal(bool aLegal) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_is_bad_tls(static_cast<uint32_t>(gActivityTLS),
                              static_cast<uint32_t>(BAD_TLS_INDEX)) != 0u) {
#else
  if (gActivityTLS == BAD_TLS_INDEX) {
#endif
    PR_NewThreadPrivateIndex(&gActivityTLS, nullptr);
  }

  PR_SetThreadPrivate(gActivityTLS, reinterpret_cast<void*>(!aLegal));
}

void nsTraceRefcnt::StartLoggingClass(const char* aClass) {
  gLogging = FullLogging;

#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_ASSERT(fb_xpcom_tr5_is_full_logging(static_cast<int32_t>(gLogging),
                                          static_cast<int32_t>(FullLogging)) !=
             0u);
  if (fb_xpcom_tr5_no_types_log(gTypesToLog ? 1u : 0u) != 0u) {
#else
  if (!gTypesToLog) {
#endif
    gTypesToLog = new CharPtrSet(256);
  }

  fprintf(stdout, "### StartLoggingClass %s\n", aClass);
  if (!gTypesToLog->Contains(aClass)) {
    gTypesToLog->PutEntry(aClass);
  }

  // We are deliberately not initializing gSerialNumbers here, because
  // it would cause assertions. gObjectsToLog can't be used because it
  // relies on serial numbers.

#ifdef XP_WIN
#  define ENVVAR(x) u"" x
#else
#  define ENVVAR(x) x
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_xpcom_tr5_no_refcnts_log(gRefcntsLog ? 1u : 0u) != 0u) {
#else
  if (!gRefcntsLog) {
#endif
    InitLog(ENVVAR("XPCOM_MEM_LATE_REFCNT_LOG"), "refcounts", &gRefcntsLog,
            XRE_GetProcessTypeString());
  }

#undef ENVVAR
}

#ifdef MOZ_ENABLE_FORKSERVER
void nsTraceRefcnt::CloseLogFilesAfterFork() {
  // Disable logging, and close our log files. We can't have open file
  // descriptors on the fork server during the FileDescriptorShuffle
  // (bug 1909125).
  gLogging = NoLogging;

  ClearLogs(true);
}

void nsTraceRefcnt::ReopenLogFilesAfterFork(const char* aProcType) {
  // Create log files with the correct process type in the name.
  // This will re-initialize gLogging after it was cleared in
  // CloseLogFilesAfterFork.
  DoInitTraceLog(aProcType);
}
#endif
