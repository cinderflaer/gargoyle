/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SessionHistoryEntry.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif
#include "ipc/IPCMessageUtilsSpecializations.h"
#include "mozilla/dom/SessionHistoryEntry.h"
#include "nsCOMPtr.h"
#include "nsContentUtils.h"
#include "nsDocShell.h"
#include "nsDocShellLoadState.h"
#include "nsFrameLoader.h"
#include "nsIFormPOSTActionChannel.h"
#include "nsIHttpChannel.h"
#include "nsIUploadChannel2.h"
#include "nsIXULRuntime.h"
#include "nsSHEntryShared.h"
#include "nsSHistory.h"
#include "nsStreamUtils.h"
#include "nsStructuredCloneContainer.h"
#include "nsXULAppAPI.h"
#include "mozilla/PresState.h"
#include "mozilla/StaticPrefs_fission.h"
#include "mozilla/dom/BindingIPCUtils.h"
#include "mozilla/dom/BrowserParent.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/ContentChild.h"
#include "mozilla/dom/ContentParent.h"
#include "mozilla/dom/CSPMessageUtils.h"
#include "mozilla/dom/PolicyContainerMessageUtils.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/DocumentBinding.h"
#include "mozilla/dom/DOMTypes.h"
#include "mozilla/dom/NavigationAPIIPCUtils.h"
#include "mozilla/dom/nsCSPContext.h"
#include "mozilla/dom/nsCSPUtils.h"
#include "mozilla/dom/PermissionMessageUtils.h"
#include "mozilla/dom/PolicyContainer.h"
#include "mozilla/dom/ReferrerInfoUtils.h"
#include "mozilla/ipc/ProtocolUtils.h"
#include "mozilla/ipc/URIUtils.h"

extern mozilla::LazyLogModule gSHLog;

namespace mozilla {
namespace dom {

// Only store policy container for loads that can't carry it themselves
// (about:blank, about:srcdoc, blob:, data:, ...)
// bug 1867137, bug 2011236
static nsIPolicyContainer* PolicyContainerToStore(
    nsIURI* aURI, nsIPolicyContainer* aPolicyContainer) {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_media_shet_should_store_pc(CSP_ShouldURIInheritCSP(aURI) ? 1 : 0) !=
                 0
             ? aPolicyContainer
             : nullptr;
#else
  return CSP_ShouldURIInheritCSP(aURI) ? aPolicyContainer : nullptr;
#endif
}

SessionHistoryInfo::SessionHistoryInfo(nsDocShellLoadState* aLoadState,
                                       nsIChannel* aChannel)
    : mURI(aLoadState->URI()),
      mOriginalURI(aLoadState->OriginalURI()),
      mResultPrincipalURI(aLoadState->ResultPrincipalURI()),
      mUnstrippedURI(aLoadState->GetUnstrippedURI()),
      mLoadType(aLoadState->LoadType()),
#ifdef MOZ_FIREBLOOD_GECKO
      mSrcdocData(
          fb_media_shet_srcdoc_is_void(aLoadState->SrcdocData().IsVoid() ? 1
                                                                         : 0) !=
                  0
              ? Nothing()
              : Some(aLoadState->SrcdocData())),
#else
      mSrcdocData(aLoadState->SrcdocData().IsVoid()
                      ? Nothing()
                      : Some(aLoadState->SrcdocData())),
#endif
      mBaseURI(aLoadState->BaseURI()),
      mNavigationAPIState(static_cast<nsStructuredCloneContainer*>(
          aLoadState->GetNavigationAPIState())),
      mLoadReplace(aLoadState->LoadReplace()),
      mHasUserActivation(aLoadState->HasValidUserGestureActivation()),
      mSharedState(SharedState::Create(
          aLoadState->TriggeringPrincipal(), aLoadState->PrincipalToInherit(),
          aLoadState->PartitionedPrincipalToInherit(),
          PolicyContainerToStore(aLoadState->URI(),
                                 aLoadState->PolicyContainer()),
          /* FIXME Is this correct? */
          aLoadState->TypeHint())) {
  MOZ_DIAGNOSTIC_ASSERT(!mURI->SchemeIs("javascript"));

  // Verify the documented purpose of mBaseURI.
#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_DIAGNOSTIC_ASSERT(
      fb_media_she2_is_base_uri_assert_ok(
          !mBaseURI ? 1 : 0, mSrcdocData ? 1 : 0,
          (aLoadState->TriggeringPrincipal() &&
           aLoadState->TriggeringPrincipal()->IsSystemPrincipal())
              ? 1
              : 0) != 0);
#else
  MOZ_DIAGNOSTIC_ASSERT(
      !mBaseURI || mSrcdocData ||
      (aLoadState->TriggeringPrincipal() &&
       aLoadState->TriggeringPrincipal()->IsSystemPrincipal()));
#endif

  // Pull the upload stream off of the channel instead of the load state, as
  // ownership has already been transferred from the load state to the channel.
  nsCOMPtr<nsIUploadChannel2> postChannel = do_QueryInterface(aChannel);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_shet_has_post_channel(postChannel != nullptr ? 1 : 0) != 0) {
#else
  if (postChannel) {
#endif
    int64_t contentLength;
    MOZ_ALWAYS_SUCCEEDS(postChannel->CloneUploadStream(
        &contentLength, getter_AddRefs(mPostData)));
    MOZ_ASSERT_IF(mPostData, NS_InputStreamIsCloneable(mPostData));
  }

  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(aChannel);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_shet_has_http_channel(httpChannel != nullptr ? 1 : 0) != 0) {
#else
  if (httpChannel) {
#endif
    mReferrerInfo = httpChannel->GetReferrerInfo();
  }

  MaybeUpdateTitleFromURI();
}

SessionHistoryInfo::SessionHistoryInfo(
    const SessionHistoryInfo& aSharedStateFrom, nsIURI* aURI)
    : mURI(aURI), mSharedState(aSharedStateFrom.mSharedState) {
#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_DIAGNOSTIC_ASSERT(
      fb_media_she2_is_not_js_uri(mURI ? 1 : 0,
                                  (mURI && mURI->SchemeIs("javascript")) ? 1
                                                                         : 0) !=
      0);
#else
  MOZ_DIAGNOSTIC_ASSERT(!mURI || !mURI->SchemeIs("javascript"));
#endif
  MaybeUpdateTitleFromURI();
  mHasUserInteraction = aSharedStateFrom.mHasUserInteraction;
}

SessionHistoryInfo::SessionHistoryInfo(
    nsIURI* aURI, nsIPrincipal* aTriggeringPrincipal,
    nsIPrincipal* aPrincipalToInherit,
    nsIPrincipal* aPartitionedPrincipalToInherit,
    nsIPolicyContainer* aPolicyContainer, const nsACString& aContentType)
    : mURI(aURI),
      mSharedState(SharedState::Create(
          aTriggeringPrincipal, aPrincipalToInherit,
          aPartitionedPrincipalToInherit, aPolicyContainer, aContentType)) {
  MOZ_DIAGNOSTIC_ASSERT(!mURI || !mURI->SchemeIs("javascript"));
  MaybeUpdateTitleFromURI();
}

SessionHistoryInfo::SessionHistoryInfo(
    nsIChannel* aChannel, uint32_t aLoadType,
    nsIPrincipal* aPartitionedPrincipalToInherit,
    nsIPolicyContainer* aPolicyContainer) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_shet_final_uri_failed(
          NS_FAILED(NS_GetFinalChannelURI(aChannel, getter_AddRefs(mURI)))
              ? 1
              : 0) != 0) {
#else
  if (NS_FAILED(NS_GetFinalChannelURI(aChannel, getter_AddRefs(mURI)))) {
#endif
    NS_WARNING("NS_GetFinalChannelURI somehow failed in SessionHistoryInfo?");
    aChannel->GetURI(getter_AddRefs(mURI));
  }
  MOZ_DIAGNOSTIC_ASSERT(!mURI->SchemeIs("javascript"));
  mLoadType = aLoadType;

  nsCOMPtr<nsILoadInfo> loadInfo;
  aChannel->GetLoadInfo(getter_AddRefs(loadInfo));

  loadInfo->GetResultPrincipalURI(getter_AddRefs(mResultPrincipalURI));
  loadInfo->GetUnstrippedURI(getter_AddRefs(mUnstrippedURI));
  loadInfo->GetTriggeringPrincipal(
      getter_AddRefs(mSharedState.Get()->mTriggeringPrincipal));
  loadInfo->GetPrincipalToInherit(
      getter_AddRefs(mSharedState.Get()->mPrincipalToInherit));

  mSharedState.Get()->mPartitionedPrincipalToInherit =
      aPartitionedPrincipalToInherit;
  mSharedState.Get()->mPolicyContainer =
      PolicyContainerToStore(mURI, aPolicyContainer);
  aChannel->GetContentType(mSharedState.Get()->mContentType);
  aChannel->GetOriginalURI(getter_AddRefs(mOriginalURI));

  uint32_t loadFlags;
  aChannel->GetLoadFlags(&loadFlags);
#ifdef MOZ_FIREBLOOD_GECKO
  mLoadReplace =
      fb_media_shet_is_load_replace(
          loadFlags, static_cast<uint32_t>(nsIChannel::LOAD_REPLACE)) != 0;
#else
  mLoadReplace = !!(loadFlags & nsIChannel::LOAD_REPLACE);
#endif

  MaybeUpdateTitleFromURI();

  if (nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(aChannel)) {
    mReferrerInfo = httpChannel->GetReferrerInfo();
  }
}

void SessionHistoryInfo::MaybeUpdateTitleFromURI() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_shet_should_update_title(
          mTitle.IsEmpty() ? 1 : 0,
          fb_media_shet_has_uri(mURI != nullptr ? 1 : 0)) != 0) {
    // Default title is the URL.
    nsAutoCString spec;
    if (fb_media_shet_spec_ok(NS_SUCCEEDED(mURI->GetSpec(spec)) ? 1 : 0) != 0) {
      AppendUTF8toUTF16(spec, mTitle);
      MOZ_DIAGNOSTIC_ASSERT(
          fb_media_shet_title_len_valid(static_cast<uint64_t>(mTitle.Length())) >=
          0);
    }
  }
#else
  if (mTitle.IsEmpty() && mURI) {
    // Default title is the URL.
    nsAutoCString spec;
    if (NS_SUCCEEDED(mURI->GetSpec(spec))) {
      AppendUTF8toUTF16(spec, mTitle);
    }
  }
#endif
}

already_AddRefed<nsIInputStream> SessionHistoryInfo::GetPostData() const {
  // Return a clone of our post data stream. Our caller will either be
  // transferring this stream to a different SessionHistoryInfo, or passing it
  // off to necko/another process which will consume it, and we want to preserve
  // our local instance.
  nsCOMPtr<nsIInputStream> postData;
  if (mPostData) {
    MOZ_ALWAYS_SUCCEEDS(
        NS_CloneInputStream(mPostData, getter_AddRefs(postData)));
  }
  return postData.forget();
}

void SessionHistoryInfo::SetPostData(nsIInputStream* aPostData) {
  MOZ_ASSERT_IF(aPostData, NS_InputStreamIsCloneable(aPostData));
  mPostData = aPostData;
}

uint64_t SessionHistoryInfo::SharedId() const {
  return mSharedState.Get()->mId;
}

Maybe<NewSessionHistorySharedState> SessionHistoryInfo::NewSharedStateRequest()
    const {
  MOZ_ASSERT(XRE_IsContentProcess());
  SHEntrySharedState* state = mSharedState.Get();
  if (!nsContentUtils::IsProcessSpecificIdFrom(state->mId, XRE_GetChildID())) {
    return Nothing();
  }
  return Some(NewSessionHistorySharedState{state->mId, state->mPolicyContainer,
                                           state->mContentType});
}

void SessionHistoryInfo::SetSharedState(SHEntrySharedParentState* aState) {
  MOZ_ASSERT(XRE_IsParentProcess());
  mSharedState.Set(aState);
}

nsILayoutHistoryState* SessionHistoryInfo::GetLayoutHistoryState() {
  return mSharedState.Get()->mLayoutHistoryState;
}

void SessionHistoryInfo::SetLayoutHistoryState(nsILayoutHistoryState* aState) {
  mSharedState.Get()->mLayoutHistoryState = aState;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ptr_nn(mSharedState.Get()->mLayoutHistoryState ? 1 : 0)) {
    mSharedState.Get()->mLayoutHistoryState->SetScrollPositionOnly(
        fb_media_she2_is_scroll_pos_only(
            mSharedState.Get()->mSaveLayoutState ? 1 : 0) != 0);
  }
#else
  if (mSharedState.Get()->mLayoutHistoryState) {
    mSharedState.Get()->mLayoutHistoryState->SetScrollPositionOnly(
        !mSharedState.Get()->mSaveLayoutState);
  }
#endif
}

nsIPrincipal* SessionHistoryInfo::GetTriggeringPrincipal() const {
  return mSharedState.Get()->mTriggeringPrincipal;
}

nsIPrincipal* SessionHistoryInfo::GetPrincipalToInherit() const {
  return mSharedState.Get()->mPrincipalToInherit;
}

nsIPrincipal* SessionHistoryInfo::GetPartitionedPrincipalToInherit() const {
  return mSharedState.Get()->mPartitionedPrincipalToInherit;
}

void SessionHistoryInfo::SetPartitionedPrincipalToInherit(
    nsIPrincipal* aPartitionedPrincipal) {
  mSharedState.Get()->mPartitionedPrincipalToInherit = aPartitionedPrincipal;
}

nsIPolicyContainer* SessionHistoryInfo::GetPolicyContainer() const {
  return mSharedState.Get()->mPolicyContainer;
}

uint32_t SessionHistoryInfo::GetCacheKey() const {
  return mSharedState.Get()->mCacheKey;
}

void SessionHistoryInfo::SetCacheKey(uint32_t aCacheKey) {
  mSharedState.Get()->mCacheKey = aCacheKey;
}

bool SessionHistoryInfo::IsSubFrame() const {
  return mSharedState.Get()->mIsFrameNavigation;
}

nsIStructuredCloneContainer* SessionHistoryInfo::GetNavigationAPIState() const {
  return mNavigationAPIState.get();
}

void SessionHistoryInfo::SetNavigationAPIState(
    nsIStructuredCloneContainer* aState) {
  mNavigationAPIState = static_cast<nsStructuredCloneContainer*>(aState);
}

void SessionHistoryInfo::SetSaveLayoutStateFlag(bool aSaveLayoutStateFlag) {
  MOZ_ASSERT(XRE_IsParentProcess());
  static_cast<SHEntrySharedParentState*>(mSharedState.Get())->mSaveLayoutState =
      aSaveLayoutStateFlag;
}

void SessionHistoryInfo::FillLoadInfo(nsDocShellLoadState& aLoadState) const {
  aLoadState.SetOriginalURI(mOriginalURI);
  aLoadState.SetMaybeResultPrincipalURI(Some(mResultPrincipalURI));
  aLoadState.SetUnstrippedURI(mUnstrippedURI);
  aLoadState.SetBaseURI(mBaseURI);
  aLoadState.SetLoadReplace(mLoadReplace);
  nsCOMPtr<nsIInputStream> postData = GetPostData();
  aLoadState.SetPostDataStream(postData);
  aLoadState.SetReferrerInfo(mReferrerInfo);

  aLoadState.SetTypeHint(mSharedState.Get()->mContentType);
  aLoadState.SetTriggeringPrincipal(mSharedState.Get()->mTriggeringPrincipal);
  aLoadState.SetPrincipalToInherit(mSharedState.Get()->mPrincipalToInherit);
  aLoadState.SetPartitionedPrincipalToInherit(
      mSharedState.Get()->mPartitionedPrincipalToInherit);
  aLoadState.SetPolicyContainer(mSharedState.Get()->mPolicyContainer);

  // Do not inherit principal from document (security-critical!);
  uint32_t flags = nsDocShell::InternalLoad::INTERNAL_LOAD_FLAGS_NONE;

  // Passing nullptr as aSourceDocShell gives the same behaviour as before
  // aSourceDocShell was introduced. According to spec we should be passing
  // the source browsing context that was used when the history entry was
  // first created. bug 947716 has been created to address this issue.
  nsAutoString srcdoc;
  if (mSrcdocData) {
    srcdoc = mSrcdocData.value();
#ifdef MOZ_FIREBLOOD_GECKO
    flags = fb_media_she2_or_srcdoc_flag(
        flags, nsDocShell::InternalLoad::INTERNAL_LOAD_FLAGS_IS_SRCDOC);
#else
    flags |= nsDocShell::InternalLoad::INTERNAL_LOAD_FLAGS_IS_SRCDOC;
#endif
  } else {
    srcdoc = VoidString();
  }
  aLoadState.SetSrcdocData(srcdoc);
  aLoadState.SetInternalLoadFlags(flags);

  aLoadState.SetFirstParty(true);

  // When we create a load state from the history info we already know if
  // https-first was able to upgrade the request from http to https. There is no
  // point in re-retrying to upgrade. On a reload we still want to check,
  // because the exemptions set by the user could have changed.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_not_reload_cmd(mLoadType,
                                      nsIDocShell::LOAD_CMD_RELOAD)) {
#else
  if ((mLoadType & nsIDocShell::LOAD_CMD_RELOAD) == 0) {
#endif
    aLoadState.SetIsExemptFromHTTPSFirstMode(true);
  }
}
/* static */
SessionHistoryInfo::SharedState SessionHistoryInfo::SharedState::Create(
    nsIPrincipal* aTriggeringPrincipal, nsIPrincipal* aPrincipalToInherit,
    nsIPrincipal* aPartitionedPrincipalToInherit,
    nsIPolicyContainer* aPolicyContainer, const nsACString& aContentType) {
  if (XRE_IsParentProcess()) {
    return SharedState(new SHEntrySharedParentState(
        aTriggeringPrincipal, aPrincipalToInherit,
        aPartitionedPrincipalToInherit, aPolicyContainer, aContentType));
  }

  return SharedState(std::make_unique<SHEntrySharedState>(
      aTriggeringPrincipal, aPrincipalToInherit, aPartitionedPrincipalToInherit,
      aPolicyContainer, aContentType));
}

SessionHistoryInfo::SharedState::SharedState() { Init(); }

SessionHistoryInfo::SharedState::SharedState(
    const SessionHistoryInfo::SharedState& aOther) {
  Init(aOther);
}

SessionHistoryInfo::SharedState::SharedState(
    const Maybe<const SessionHistoryInfo::SharedState&>& aOther) {
  if (aOther.isSome()) {
    Init(aOther.ref());
  } else {
    Init();
  }
}

SessionHistoryInfo::SharedState::~SharedState() {
  if (XRE_IsParentProcess()) {
    mParent
        .RefPtr<SHEntrySharedParentState>::~RefPtr<SHEntrySharedParentState>();
  } else {
    mChild
        .std::unique_ptr<SHEntrySharedState>::~unique_ptr<SHEntrySharedState>();
  }
}

SessionHistoryInfo::SharedState& SessionHistoryInfo::SharedState::operator=(
    const SessionHistoryInfo::SharedState& aOther) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_diff_shared_state(this == &aOther ? 1 : 0)) {
    if (fb_media_she2_is_is_parent_proc(XRE_IsParentProcess() ? 1 : 0)) {
#else
  if (this != &aOther) {
    if (XRE_IsParentProcess()) {
#endif
      mParent = aOther.mParent;
    } else {
      mChild = std::make_unique<SHEntrySharedState>(*aOther.mChild);
    }
  }
  return *this;
}

SHEntrySharedState* SessionHistoryInfo::SharedState::Get() const {
  if (XRE_IsParentProcess()) {
    return mParent;
  }

  return mChild.get();
}

void SessionHistoryInfo::SharedState::ChangeId(uint64_t aId) {
  if (XRE_IsParentProcess()) {
    mParent->ChangeId(aId);
  } else {
    mChild->mId = aId;
  }
}

void SessionHistoryInfo::SharedState::Init() {
  if (XRE_IsParentProcess()) {
    new (&mParent)
        RefPtr<SHEntrySharedParentState>(new SHEntrySharedParentState());
  } else {
    new (&mChild)
        UniquePtr<SHEntrySharedState>(std::make_unique<SHEntrySharedState>());
  }
}

void SessionHistoryInfo::SharedState::Init(
    const SessionHistoryInfo::SharedState& aOther) {
  if (XRE_IsParentProcess()) {
    new (&mParent) RefPtr<SHEntrySharedParentState>(aOther.mParent);
  } else {
    new (&mChild) UniquePtr<SHEntrySharedState>(
        std::make_unique<SHEntrySharedState>(*aOther.mChild));
  }
}

static uint64_t gLoadingSessionHistoryInfoLoadId = 0;

nsTHashMap<nsUint64HashKey, SessionHistoryEntry::LoadingEntry>*
    SessionHistoryEntry::sLoadIdToEntry = nullptr;

LoadingSessionHistoryInfo::LoadingSessionHistoryInfo(
    SessionHistoryEntry* aEntry)
    : mInfo(aEntry->Info()), mLoadId(++gLoadingSessionHistoryInfoLoadId) {
  SessionHistoryEntry::SetByLoadId(mLoadId, aEntry);
}

LoadingSessionHistoryInfo::LoadingSessionHistoryInfo(
    SessionHistoryEntry* aEntry, const LoadingSessionHistoryInfo* aInfo)
    : mInfo(aEntry->Info()),
      mTriggeringNavigationType(aInfo->mTriggeringNavigationType),
      mLoadId(aInfo->mLoadId),
      mLoadIsFromSessionHistory(aInfo->mLoadIsFromSessionHistory),
      mOffset(aInfo->mOffset),
      mLoadingCurrentEntry(aInfo->mLoadingCurrentEntry) {
  MOZ_ASSERT(SessionHistoryEntry::GetByLoadId(mLoadId)->mEntry == aEntry);
}

LoadingSessionHistoryInfo::LoadingSessionHistoryInfo(
    const SessionHistoryInfo& aInfo)
    : mInfo(aInfo), mLoadId(UINT64_MAX) {}

already_AddRefed<nsDocShellLoadState>
LoadingSessionHistoryInfo::CreateLoadInfo() const {
  RefPtr loadState = MakeRefPtr<nsDocShellLoadState>(mInfo.GetURI());

  mInfo.FillLoadInfo(*loadState);

  loadState->SetLoadingSessionHistoryInfo(*this);

  return loadState.forget();
}

static uint32_t gEntryID;

SessionHistoryEntry::LoadingEntry* SessionHistoryEntry::GetByLoadId(
    uint64_t aLoadId) {
  MOZ_ASSERT(XRE_IsParentProcess());
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ptr_null(sLoadIdToEntry ? 1 : 0)) {
#else
  if (!sLoadIdToEntry) {
#endif
    return nullptr;
  }

  return sLoadIdToEntry->Lookup(aLoadId).DataPtrOrNull();
}

void SessionHistoryEntry::SetByLoadId(uint64_t aLoadId,
                                      SessionHistoryEntry* aEntry) {
  if (!sLoadIdToEntry) {
    sLoadIdToEntry = new nsTHashMap<nsUint64HashKey, LoadingEntry>();
  }

  MOZ_LOG(
      gSHLog, LogLevel::Verbose,
      ("SessionHistoryEntry::SetByLoadId(%" PRIu64 " - %p)", aLoadId, aEntry));
  sLoadIdToEntry->InsertOrUpdate(
      aLoadId, LoadingEntry{
                   .mEntry = aEntry,
                   .mInfoSnapshotForValidation =
                       std::make_unique<SessionHistoryInfo>(aEntry->Info()),
               });
}

void SessionHistoryEntry::RemoveLoadId(uint64_t aLoadId) {
  MOZ_ASSERT(XRE_IsParentProcess());
  if (!sLoadIdToEntry) {
    return;
  }

  MOZ_LOG(gSHLog, LogLevel::Verbose,
          ("SHEntry::RemoveLoadId(%" PRIu64 ")", aLoadId));
  sLoadIdToEntry->Remove(aLoadId);
}

SessionHistoryEntry::SessionHistoryEntry()
    : mInfo(std::make_unique<SessionHistoryInfo>()), mID(++gEntryID) {}

SessionHistoryEntry::SessionHistoryEntry(nsDocShellLoadState* aLoadState,
                                         nsIChannel* aChannel)
    : mInfo(std::make_unique<SessionHistoryInfo>(aLoadState, aChannel)),
      mID(++gEntryID) {}

SessionHistoryEntry::SessionHistoryEntry(SessionHistoryInfo* aInfo)
    : mInfo(std::make_unique<SessionHistoryInfo>(*aInfo)), mID(++gEntryID) {}

SessionHistoryEntry::SessionHistoryEntry(const SessionHistoryEntry& aEntry)
    : mInfo(std::make_unique<SessionHistoryInfo>(*aEntry.mInfo)),
      mParent(aEntry.mParent),
      mID(aEntry.mID),
      mBCHistoryLength(aEntry.mBCHistoryLength) {}

SessionHistoryEntry::~SessionHistoryEntry() {
  // Null out the mParent pointers on all our kids.
  for (nsISHEntry* entry : mChildren) {
    if (entry) {
      entry->SetParent(nullptr);
    }
  }

  if (sLoadIdToEntry) {
#ifdef MOZ_FIREBLOOD_GECKO
    sLoadIdToEntry->RemoveIf([this](auto& aIter) {
      return fb_media_she2_is_remove_load_id_match(
                 aIter.Data().mEntry == this ? 1 : 0) != 0;
    });
#else
    sLoadIdToEntry->RemoveIf(
        [this](auto& aIter) { return aIter.Data().mEntry == this; });
#endif
    if (sLoadIdToEntry->IsEmpty()) {
      delete sLoadIdToEntry;
      sLoadIdToEntry = nullptr;
    }
  }
}

NS_IMPL_ISUPPORTS(SessionHistoryEntry, nsISHEntry, SessionHistoryEntry,
                  nsISupportsWeakReference)

NS_IMETHODIMP
SessionHistoryEntry::GetURI(nsIURI** aURI) {
  nsCOMPtr<nsIURI> uri = mInfo->mURI;
  uri.forget(aURI);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetURI(nsIURI* aURI) {
  MOZ_DIAGNOSTIC_ASSERT(!aURI->SchemeIs("javascript"));
  mInfo->mURI = aURI;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetOriginalURI(nsIURI** aOriginalURI) {
  nsCOMPtr<nsIURI> originalURI = mInfo->mOriginalURI;
  originalURI.forget(aOriginalURI);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetOriginalURI(nsIURI* aOriginalURI) {
  mInfo->mOriginalURI = aOriginalURI;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetResultPrincipalURI(nsIURI** aResultPrincipalURI) {
  nsCOMPtr<nsIURI> resultPrincipalURI = mInfo->mResultPrincipalURI;
  resultPrincipalURI.forget(aResultPrincipalURI);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetResultPrincipalURI(nsIURI* aResultPrincipalURI) {
  mInfo->mResultPrincipalURI = aResultPrincipalURI;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetUnstrippedURI(nsIURI** aUnstrippedURI) {
  nsCOMPtr<nsIURI> unstrippedURI = mInfo->mUnstrippedURI;
  unstrippedURI.forget(aUnstrippedURI);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetUnstrippedURI(nsIURI* aUnstrippedURI) {
  mInfo->mUnstrippedURI = aUnstrippedURI;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetLoadReplace(bool* aLoadReplace) {
  *aLoadReplace = mInfo->mLoadReplace;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetLoadReplace(bool aLoadReplace) {
  mInfo->mLoadReplace = aLoadReplace;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetTitle(nsAString& aTitle) {
  aTitle = mInfo->mTitle;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetTitle(const nsAString& aTitle) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_title_unchanged(
          aTitle.Equals(mInfo->GetTitle()) ? 1 : 0)) {
#else
  if (aTitle.Equals(mInfo->GetTitle())) {
#endif
    return NS_OK;
  }

  mInfo->SetTitle(aTitle);
  if (nsCOMPtr<nsISHistory> sHistory =
          do_QueryReferent(SharedInfo()->mSHistory)) {
    sHistory->NotifyOnEntryUpdated(this);
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetName(nsAString& aName) {
  aName = mInfo->mName;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetName(const nsAString& aName) {
  mInfo->mName = aName;
  if (nsCOMPtr<nsISHistory> sHistory =
          do_QueryReferent(SharedInfo()->mSHistory)) {
    sHistory->NotifyOnEntryUpdated(this);
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetIsSubFrame(bool* aIsSubFrame) {
  *aIsSubFrame = SharedInfo()->mIsFrameNavigation;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetIsSubFrame(bool aIsSubFrame) {
  SharedInfo()->mIsFrameNavigation = aIsSubFrame;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetHasUserInteraction(bool* aFlag) {
  // The back button and menulist deal with root/top-level
  // session history entries, thus we annotate only the root entry.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_parent_entry_null(mParent ? 1 : 0)) {
#else
  if (!mParent) {
#endif
    *aFlag = mInfo->mHasUserInteraction;
  } else {
    nsCOMPtr<nsISHEntry> root = nsSHistory::GetRootSHEntry(this);
    root->GetHasUserInteraction(aFlag);
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetHasUserInteraction(bool aFlag) {
  // The back button and menulist deal with root/top-level
  // session history entries, thus we annotate only the root entry.
  if (!mParent) {
    mInfo->mHasUserInteraction = aFlag;
  } else {
    nsCOMPtr<nsISHEntry> root = nsSHistory::GetRootSHEntry(this);
    root->SetHasUserInteraction(aFlag);
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetHasUserActivation(bool* aFlag) {
  *aFlag = mInfo->mHasUserActivation;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetHasUserActivation(bool aFlag) {
  mInfo->mHasUserActivation = aFlag;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetReferrerInfo(nsIReferrerInfo** aReferrerInfo) {
  nsCOMPtr<nsIReferrerInfo> referrerInfo = mInfo->mReferrerInfo;
  referrerInfo.forget(aReferrerInfo);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetReferrerInfo(nsIReferrerInfo* aReferrerInfo) {
  mInfo->mReferrerInfo = aReferrerInfo;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetIsInBFCache(bool* aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  *aResult = fb_media_she2_is_in_bfcache(SharedInfo()->mFrameLoader ? 1 : 0) != 0;
#else
  *aResult = !!SharedInfo()->mFrameLoader;
#endif
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetSticky(bool* aSticky) {
  *aSticky = SharedInfo()->mSticky;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetSticky(bool aSticky) {
  SharedInfo()->mSticky = aSticky;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetPostData(nsIInputStream** aPostData) {
  *aPostData = mInfo->GetPostData().take();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetPostData(nsIInputStream* aPostData) {
  mInfo->SetPostData(aPostData);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetHasPostData(bool* aResult) {
  *aResult = mInfo->HasPostData();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetLayoutHistoryState(
    nsILayoutHistoryState** aLayoutHistoryState) {
  nsCOMPtr<nsILayoutHistoryState> layoutHistoryState =
      SharedInfo()->mLayoutHistoryState;
  layoutHistoryState.forget(aLayoutHistoryState);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetLayoutHistoryState(
    nsILayoutHistoryState* aLayoutHistoryState) {
  SharedInfo()->mLayoutHistoryState = aLayoutHistoryState;
  if (SharedInfo()->mLayoutHistoryState) {
    SharedInfo()->mLayoutHistoryState->SetScrollPositionOnly(
        !SharedInfo()->mSaveLayoutState);
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetParent(nsISHEntry** aParent) {
  nsCOMPtr<nsISHEntry> parent = do_QueryReferent(mParent);
  parent.forget(aParent);
  return NS_OK;
}

already_AddRefed<SessionHistoryEntry> SessionHistoryEntry::GetParent() {
  RefPtr<SessionHistoryEntry> parent = do_QueryReferent(mParent);
  return parent.forget();
}

NS_IMETHODIMP
SessionHistoryEntry::SetParent(nsISHEntry* aParent) {
  mParent = do_GetWeakReference(aParent);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetLoadType(uint32_t* aLoadType) {
  *aLoadType = mInfo->mLoadType;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetLoadType(uint32_t aLoadType) {
  mInfo->mLoadType = aLoadType;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetID(uint32_t* aID) {
  *aID = mID;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetID(uint32_t aID) {
  mID = aID;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetCacheKey(uint32_t* aCacheKey) {
  *aCacheKey = SharedInfo()->mCacheKey;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetCacheKey(uint32_t aCacheKey) {
  SharedInfo()->mCacheKey = aCacheKey;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetSaveLayoutStateFlag(bool* aSaveLayoutStateFlag) {
  *aSaveLayoutStateFlag = SharedInfo()->mSaveLayoutState;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetSaveLayoutStateFlag(bool aSaveLayoutStateFlag) {
  SharedInfo()->mSaveLayoutState = aSaveLayoutStateFlag;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetContentType(nsACString& aContentType) {
  aContentType = SharedInfo()->mContentType;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetContentType(const nsACString& aContentType) {
  SharedInfo()->mContentType = aContentType;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetURIWasModified(bool* aURIWasModified) {
  *aURIWasModified = mInfo->mURIWasModified;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetURIWasModified(bool aURIWasModified) {
  mInfo->mURIWasModified = aURIWasModified;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetTriggeringPrincipal(
    nsIPrincipal** aTriggeringPrincipal) {
  nsCOMPtr<nsIPrincipal> triggeringPrincipal =
      SharedInfo()->mTriggeringPrincipal;
  triggeringPrincipal.forget(aTriggeringPrincipal);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetTriggeringPrincipal(
    nsIPrincipal* aTriggeringPrincipal) {
  SharedInfo()->mTriggeringPrincipal = aTriggeringPrincipal;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetPrincipalToInherit(nsIPrincipal** aPrincipalToInherit) {
  nsCOMPtr<nsIPrincipal> principalToInherit = SharedInfo()->mPrincipalToInherit;
  principalToInherit.forget(aPrincipalToInherit);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetPrincipalToInherit(nsIPrincipal* aPrincipalToInherit) {
  SharedInfo()->mPrincipalToInherit = aPrincipalToInherit;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetPartitionedPrincipalToInherit(
    nsIPrincipal** aPartitionedPrincipalToInherit) {
  nsCOMPtr<nsIPrincipal> partitionedPrincipalToInherit =
      SharedInfo()->mPartitionedPrincipalToInherit;
  partitionedPrincipalToInherit.forget(aPartitionedPrincipalToInherit);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetPartitionedPrincipalToInherit(
    nsIPrincipal* aPartitionedPrincipalToInherit) {
  SharedInfo()->mPartitionedPrincipalToInherit = aPartitionedPrincipalToInherit;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetPolicyContainer(nsIPolicyContainer** aPolicyContainer) {
  nsCOMPtr<nsIPolicyContainer> policyContainer = SharedInfo()->mPolicyContainer;
  policyContainer.forget(aPolicyContainer);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetPolicyContainer(nsIPolicyContainer* aPolicyContainer) {
  nsCOMPtr<nsIURI> uri = mInfo->mURI;
  if (CSP_ShouldURIInheritCSP(uri)) {
    SharedInfo()->mPolicyContainer = aPolicyContainer;
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetStateData(nsIStructuredCloneContainer** aStateData) {
  RefPtr<nsStructuredCloneContainer> stateData = mInfo->mStateData;
  stateData.forget(aStateData);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetStateData(nsIStructuredCloneContainer* aStateData) {
  mInfo->mStateData = static_cast<nsStructuredCloneContainer*>(aStateData);
  return NS_OK;
}

const nsID& SessionHistoryEntry::DocshellID() const {
  return SharedInfo()->mDocShellID;
}

NS_IMETHODIMP
SessionHistoryEntry::GetDocshellID(nsID& aDocshellID) {
  aDocshellID = DocshellID();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetDocshellID(const nsID& aDocshellID) {
  SharedInfo()->mDocShellID = aDocshellID;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetNavigationKey(nsID& aNavigationKey) {
  aNavigationKey = mInfo->NavigationKey();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetNavigationKey(const nsID& aNavigationKey) {
  mInfo->mNavigationKey = aNavigationKey;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetNavigationId(nsID& aNavigationId) {
  aNavigationId = mInfo->NavigationId();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetNavigationId(const nsID& aNavigationId) {
  mInfo->mNavigationId = aNavigationId;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetIsSrcdocEntry(bool* aIsSrcdocEntry) {
  *aIsSrcdocEntry = mInfo->mSrcdocData.isSome();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetSrcdocData(nsAString& aSrcdocData) {
  aSrcdocData = mInfo->mSrcdocData.valueOr(EmptyString());
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetSrcdocData(const nsAString& aSrcdocData) {
  mInfo->mSrcdocData = Some(nsString(aSrcdocData));
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetBaseURI(nsIURI** aBaseURI) {
  nsCOMPtr<nsIURI> baseURI = mInfo->mBaseURI;
  baseURI.forget(aBaseURI);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetBaseURI(nsIURI* aBaseURI) {
  mInfo->mBaseURI = aBaseURI;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetScrollRestorationIsManual(
    bool* aScrollRestorationIsManual) {
  *aScrollRestorationIsManual = mInfo->mScrollRestorationIsManual;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetScrollRestorationIsManual(
    bool aScrollRestorationIsManual) {
  mInfo->mScrollRestorationIsManual = aScrollRestorationIsManual;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetShistory(nsISHistory** aShistory) {
  nsCOMPtr<nsISHistory> sHistory = do_QueryReferent(SharedInfo()->mSHistory);
  sHistory.forget(aShistory);
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetShistory(nsISHistory* aShistory) {
  nsWeakPtr shistory = do_GetWeakReference(aShistory);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_shistory_conflict(
          SharedInfo()->mSHistory ? 1 : 0,
          SharedInfo()->mSHistory != shistory ? 1 : 0)) {
#else
  if (SharedInfo()->mSHistory && (SharedInfo()->mSHistory != shistory)) {
#endif
    MOZ_DIAGNOSTIC_CRASH("mSHistory cannot be changed once it's set");
    return NS_ERROR_FAILURE;
  }
  SharedInfo()->mSHistory = shistory;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetLastTouched(uint32_t* aLastTouched) {
  *aLastTouched = SharedInfo()->mLastTouched;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetLastTouched(uint32_t aLastTouched) {
  SharedInfo()->mLastTouched = aLastTouched;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetChildCount(int32_t* aChildCount) {
  *aChildCount = mChildren.Length();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::IsTransient(bool* aIsTransient) {
  *aIsTransient = mInfo->IsTransient();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetTransient() {
  mInfo->SetTransient();
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetScrollPosition(int32_t* aX, int32_t* aY) {
  *aX = mInfo->mScrollPositionX;
  *aY = mInfo->mScrollPositionY;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetScrollPosition(int32_t aX, int32_t aY) {
  mInfo->mScrollPositionX = aX;
  mInfo->mScrollPositionY = aY;
  return NS_OK;
}

NS_IMETHODIMP_(void)
SessionHistoryEntry::GetViewerBounds(nsIntRect& bounds) {
  bounds = SharedInfo()->mViewerBounds;
}

NS_IMETHODIMP_(void)
SessionHistoryEntry::SetViewerBounds(const nsIntRect& bounds) {
  SharedInfo()->mViewerBounds = bounds;
}

NS_IMETHODIMP
SessionHistoryEntry::InitLayoutHistoryState(
    nsILayoutHistoryState** aLayoutHistoryState) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_has_layout_state(
          SharedInfo()->mLayoutHistoryState ? 1 : 0)) {
#else
  if (!SharedInfo()->mLayoutHistoryState) {
#endif
    nsCOMPtr<nsILayoutHistoryState> historyState;
    historyState = NS_NewLayoutHistoryState();
    SetLayoutHistoryState(historyState);
  }

  return GetLayoutHistoryState(aLayoutHistoryState);
}

NS_IMETHODIMP
SessionHistoryEntry::Clone(nsISHEntry** aEntry) {
  RefPtr entry = MakeRefPtr<SessionHistoryEntry>(*this);

  // These are not copied for some reason, we're not sure why.
  entry->mInfo->mLoadType = 0;
  entry->mInfo->mScrollPositionX = 0;
  entry->mInfo->mScrollPositionY = 0;
  entry->mInfo->mScrollRestorationIsManual = false;

  entry->mInfo->mHasUserInteraction = false;

  entry.forget(aEntry);

  return NS_OK;
}

NS_IMETHODIMP_(bool)
SessionHistoryEntry::IsDynamicallyAdded() {
  return SharedInfo()->mDynamicallyCreated;
}

void SessionHistoryEntry::SetWireframe(const Maybe<Wireframe>& aWireframe) {
  mWireframe = aWireframe;
}

void SessionHistoryEntry::SetIsDynamicallyAdded(bool aDynamic) {
#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_ASSERT(fb_media_she2_is_dyn_flag_assert_ok(
                 SharedInfo()->mDynamicallyCreated ? 1 : 0, aDynamic ? 1 : 0) !=
             0);
#else
  MOZ_ASSERT_IF(SharedInfo()->mDynamicallyCreated, aDynamic);
#endif
  SharedInfo()->mDynamicallyCreated = aDynamic;
}

NS_IMETHODIMP
SessionHistoryEntry::HasDynamicallyAddedChild(bool* aHasDynamicallyAddedChild) {
  for (const auto& child : mChildren) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_dynamic_child(
            child ? 1 : 0, (child && child->IsDynamicallyAdded()) ? 1 : 0)) {
#else
    if (child && child->IsDynamicallyAdded()) {
#endif
      *aHasDynamicallyAddedChild = true;
      return NS_OK;
    }
  }
  *aHasDynamicallyAddedChild = false;
  return NS_OK;
}

NS_IMETHODIMP_(bool)
SessionHistoryEntry::HasBFCacheEntry(SHEntrySharedParentState* aEntry) {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_media_she2_is_has_bfcache_entry(SharedInfo() == aEntry ? 1 : 0) != 0;
#else
  return SharedInfo() == aEntry;
#endif
}

NS_IMETHODIMP
SessionHistoryEntry::AdoptBFCacheEntry(nsISHEntry* aEntry) {
  auto* entry = static_cast<SessionHistoryEntry*>(aEntry);
#ifdef MOZ_FIREBLOOD_GECKO
  NS_ENSURE_STATE(fb_media_she2_is_adopt_state_ok(
                      entry ? 1 : 0,
                      (entry && entry->mInfo->mSharedState.Get()) ? 1 : 0) !=
                  0);
#else
  NS_ENSURE_STATE(entry && entry->mInfo->mSharedState.Get());
#endif

  mInfo->mSharedState = entry->mInfo->mSharedState;

  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SharesDocumentWith(nsISHEntry* aEntry,
                                        bool* aSharesDocumentWith) {
  SessionHistoryEntry* entry = aEntry->GetAsSessionHistoryEntry();

  MOZ_ASSERT_IF(entry->SharedInfo() != SharedInfo(),
                entry->SharedInfo()->GetId() != SharedInfo()->GetId());

#ifdef MOZ_FIREBLOOD_GECKO
  *aSharesDocumentWith =
      fb_media_she2_is_shares_doc_eq(entry->SharedInfo() == SharedInfo() ? 1
                                                                         : 0) !=
      0;
#else
  *aSharesDocumentWith = entry->SharedInfo() == SharedInfo();
#endif
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetLoadTypeAsHistory() {
  mInfo->mLoadType = LOAD_HISTORY;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::AddChild(nsISHEntry* aChild, int32_t aOffset,
                              bool aUseRemoteSubframes) {
  AddChild(static_cast<SessionHistoryEntry*>(aChild), aOffset,
           aUseRemoteSubframes);

  return NS_OK;
}

void SessionHistoryEntry::AddChild(SessionHistoryEntry* aChild, int32_t aOffset,
                                   bool aUseRemoteSubframes) {
  if (aChild) {
    aChild->SetParent(this);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_offset_neg(aOffset)) {
#else
  if (aOffset < 0) {
#endif
    mChildren.AppendElement(aChild);
    return;
  }

  //
  // Bug 52670: Ensure children are added in order.
  //
  //  Later frames in the child list may load faster and get appended
  //  before earlier frames, causing session history to be scrambled.
  //  By growing the list here, they are added to the right position.

  int32_t length = mChildren.Length();

  //  Assert that aOffset will not be so high as to grow us a lot.
#ifdef MOZ_FIREBLOOD_GECKO
  NS_ASSERTION(fb_media_she2_is_offset_assert_ok(aOffset, length) != 0,
               "Large frames array!\n");
#else
  NS_ASSERTION(aOffset < length + 1023, "Large frames array!\n");
#endif

  // If the new child is dynamically added, try to add it to aOffset, but if
  // there are non-dynamically added children, the child must be after those.
  if (aChild && aChild->IsDynamicallyAdded()) {
#ifdef MOZ_FIREBLOOD_GECKO
    int32_t lastNonDyn = fb_media_she2_last_non_dyn_init(aOffset);
#else
    int32_t lastNonDyn = aOffset - 1;
#endif
    for (int32_t i = aOffset; i < length; ++i) {
      SessionHistoryEntry* entry = mChildren[i];
      if (entry) {
        if (entry->IsDynamicallyAdded()) {
          break;
        }

        lastNonDyn = i;
      }
    }

    // If aOffset is larger than Length(), we must first truncate the array.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_offset_gt_len(aOffset, length)) {
      mChildren.SetLength(aOffset);
    }

    mChildren.InsertElementAt(fb_media_she2_insert_after_idx(lastNonDyn),
                              aChild);
#else
    if (aOffset > length) {
      mChildren.SetLength(aOffset);
    }

    mChildren.InsertElementAt(lastNonDyn + 1, aChild);
#endif

    return;
  }

  // If the new child isn't dynamically added, it should be set to aOffset.
  // If there are dynamically added children before that, those must be moved
  // to be after aOffset.
  if (length > 0) {
#ifdef MOZ_FIREBLOOD_GECKO
    int32_t start = fb_media_sh_dyn_start_idx(length, aOffset);
#else
    int32_t start = std::min(length - 1, aOffset);
#endif
    int32_t dynEntryIndex = -1;
    DebugOnly<SessionHistoryEntry*> dynEntry = nullptr;
    for (int32_t i = start; i >= 0; --i) {
      SessionHistoryEntry* entry = mChildren[i];
      if (entry) {
        if (!entry->IsDynamicallyAdded()) {
          break;
        }

        dynEntryIndex = i;
        dynEntry = entry;
      }
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_dyn_idx_found(dynEntryIndex)) {
      mChildren.InsertElementsAt(
          dynEntryIndex, fb_media_she2_dyn_insert_count(aOffset, dynEntryIndex));
      NS_ASSERTION(mChildren[aOffset + 1] == dynEntry, "Whaat?");
    }
  }

  // Make sure there isn't anything at aOffset.
  if (fb_media_she2_is_offset_in_range_u32(
          static_cast<uint32_t>(aOffset),
          static_cast<uint32_t>(mChildren.Length()))) {
    SessionHistoryEntry* oldChild = mChildren[aOffset];
    if (fb_media_she2_is_old_child_diff(oldChild ? 1 : 0,
                                        oldChild != aChild ? 1 : 0)) {
      // Under Fission, this can happen when a network-created iframe starts
      // out in-process, moves out-of-process, and then switches back. At that
      // point, we'll create a new network-created DocShell at the same index
      // where we already have an entry for the original network-created
      // DocShell.
      //
      // This should ideally stop being an issue once the Fission-aware
      // session history rewrite is complete.
      NS_ASSERTION(
          fb_media_she2_is_old_child_assert_ok(
              aUseRemoteSubframes ? 1 : 0,
              NS_IsAboutBlank(oldChild->Info().GetURI()) ? 1 : 0) != 0,
          "Adding a child where we already have a child? This may misbehave");
      oldChild->SetParent(nullptr);
    }
#else
    if (dynEntryIndex >= 0) {
      mChildren.InsertElementsAt(dynEntryIndex, aOffset - dynEntryIndex + 1);
      NS_ASSERTION(mChildren[aOffset + 1] == dynEntry, "Whaat?");
    }
  }

  // Make sure there isn't anything at aOffset.
  if ((uint32_t)aOffset < mChildren.Length()) {
    SessionHistoryEntry* oldChild = mChildren[aOffset];
    if (oldChild && oldChild != aChild) {
      // Under Fission, this can happen when a network-created iframe starts
      // out in-process, moves out-of-process, and then switches back. At that
      // point, we'll create a new network-created DocShell at the same index
      // where we already have an entry for the original network-created
      // DocShell.
      //
      // This should ideally stop being an issue once the Fission-aware
      // session history rewrite is complete.
      NS_ASSERTION(
          aUseRemoteSubframes || NS_IsAboutBlank(oldChild->Info().GetURI()),
          "Adding a child where we already have a child? This may misbehave");
      oldChild->SetParent(nullptr);
    }
#endif
  } else {
    mChildren.SetLength(aOffset + 1);
  }

  mChildren.ReplaceElementAt(aOffset, aChild);
}

NS_IMETHODIMP
SessionHistoryEntry::RemoveChild(nsISHEntry* aChild) {
  NS_ENSURE_TRUE(aChild, NS_ERROR_FAILURE);

  RefPtr<SessionHistoryEntry> child = aChild->GetAsSessionHistoryEntry();
  RemoveChild(child);

  return NS_OK;
}

void SessionHistoryEntry::RemoveChild(SessionHistoryEntry* aChild) {
  bool childRemoved = false;
  if (aChild->IsDynamicallyAdded()) {
    childRemoved = mChildren.RemoveElement(aChild);
  } else {
    int32_t index = mChildren.IndexOf(aChild);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_remove_idx_valid(index)) {
#else
    if (index >= 0) {
#endif
      // Other alive non-dynamic child docshells still keep mChildOffset,
      // so we don't want to change the indices here.
      mChildren.ReplaceElementAt(index, nullptr);
      childRemoved = true;
    }
  }

  if (childRemoved) {
    aChild->SetParent(nullptr);

    // reduce the child count, i.e. remove empty children at the end
#ifdef MOZ_FIREBLOOD_GECKO
    for (int32_t i = mChildren.Length() - 1;
         fb_media_she2_is_trim_trailing_null(i, (i >= 0 && !mChildren[i]) ? 1
                                                                          : 0);
         --i) {
#else
    for (int32_t i = mChildren.Length() - 1; i >= 0 && !mChildren[i]; --i) {
#endif
      mChildren.RemoveElementAt(i);
    }
  }
}

NS_IMETHODIMP
SessionHistoryEntry::GetChildAt(int32_t aIndex, nsISHEntry** aChild) {
  nsCOMPtr<nsISHEntry> child = mChildren.SafeElementAt(aIndex);
  child.forget(aChild);
  return NS_OK;
}

void SessionHistoryEntry::GetChildAt(int32_t aIndex,
                                     SessionHistoryEntry** aChild) {
  RefPtr<SessionHistoryEntry> child = mChildren.SafeElementAt(aIndex);
  child.forget(aChild);
}

NS_IMETHODIMP
SessionHistoryEntry::ReplaceChild(nsISHEntry* aNewChild) {
  NS_ENSURE_STATE(aNewChild);

  RefPtr<SessionHistoryEntry> newChild = aNewChild->GetAsSessionHistoryEntry();
  return ReplaceChild(newChild) ? NS_OK : NS_ERROR_FAILURE;
}

bool SessionHistoryEntry::ReplaceChild(SessionHistoryEntry* aNewChild) {
  const nsID& docshellID = aNewChild->DocshellID();

  for (uint32_t i = 0; i < mChildren.Length(); ++i) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_replace_child_match(
            mChildren[i] ? 1 : 0,
            (mChildren[i] && docshellID == mChildren[i]->DocshellID()) ? 1
                                                                       : 0)) {
#else
    if (mChildren[i] && docshellID == mChildren[i]->DocshellID()) {
#endif
      mChildren[i]->SetParent(nullptr);
      mChildren.ReplaceElementAt(i, aNewChild);
      aNewChild->SetParent(this);

      return true;
    }
  }

  return false;
}

NS_IMETHODIMP_(void)
SessionHistoryEntry::ClearEntry() {
  int32_t childCount = GetChildCount();
  // Remove all children of this entry
#ifdef MOZ_FIREBLOOD_GECKO
  for (int32_t i = childCount; fb_media_she2_is_clear_loop_cond(i); --i) {
#else
  for (int32_t i = childCount; i > 0; --i) {
#endif
    nsCOMPtr<nsISHEntry> child;
    GetChildAt(i - 1, getter_AddRefs(child));
    RemoveChild(child);
  }
}

NS_IMETHODIMP
SessionHistoryEntry::GetBfcacheID(uint64_t* aBfcacheID) {
  *aBfcacheID = SharedInfo()->mId;
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::GetWireframe(JSContext* aCx,
                                  JS::MutableHandle<JS::Value> aOut) {
  if (mWireframe.isNothing()) {
    aOut.setNull();
  } else if (NS_WARN_IF(!mWireframe->ToObjectInternal(aCx, aOut))) {
    return NS_ERROR_FAILURE;
  }
  return NS_OK;
}

NS_IMETHODIMP
SessionHistoryEntry::SetWireframe(JSContext* aCx, JS::Handle<JS::Value> aArg) {
  if (aArg.isNullOrUndefined()) {
    mWireframe = Nothing();
    return NS_OK;
  }

  Wireframe wireframe;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_wireframe_obj_init(
          aArg.isObject() ? 1 : 0,
          (aArg.isObject() && wireframe.Init(aCx, aArg)) ? 1 : 0)) {
#else
  if (aArg.isObject() && wireframe.Init(aCx, aArg)) {
#endif
    mWireframe = Some(std::move(wireframe));
    return NS_OK;
  }

  return NS_ERROR_INVALID_ARG;
}

NS_IMETHODIMP_(void)
SessionHistoryEntry::SyncTreesForSubframeNavigation(
    nsISHEntry* aEntry, mozilla::dom::BrowsingContext* aTopBC,
    mozilla::dom::BrowsingContext* aIgnoreBC) {
  // We need to sync up the browsing context and session history trees for
  // subframe navigation.  If the load was in a subframe, we forward up to
  // the top browsing context, which will then recursively sync up all browsing
  // contexts to their corresponding entries in the new session history tree. If
  // we don't do this, then we can cache a content viewer on the wrong cloned
  // entry, and subsequently restore it at the wrong time.
  RefPtr<SessionHistoryEntry> newRootEntry =
      nsSHistory::GetRootSHEntry(aEntry->GetAsSessionHistoryEntry());
  if (newRootEntry) {
    // newRootEntry is now the new root entry.
    // Find the old root entry as well.

    // Need a strong ref. on |oldRootEntry| so it isn't destroyed when
    // SetChildHistoryEntry() does SwapHistoryEntries() (bug 304639).
    RefPtr<SessionHistoryEntry> oldRootEntry = nsSHistory::GetRootSHEntry(this);

    if (oldRootEntry) {
      nsSHistory::SwapEntriesData data = {aIgnoreBC, newRootEntry, nullptr};
      nsSHistory::SetChildHistoryEntry(oldRootEntry, aTopBC, 0, &data);
    }
  }
}

void SessionHistoryEntry::ReplaceWith(const SessionHistoryEntry& aSource) {
  mInfo = std::make_unique<SessionHistoryInfo>(*aSource.mInfo);
  mChildren.Clear();
}

SHEntrySharedParentState* SessionHistoryEntry::SharedInfo() const {
  return static_cast<SHEntrySharedParentState*>(mInfo->mSharedState.Get());
}

void SessionHistoryEntry::SetFrameLoader(nsFrameLoader* aFrameLoader) {
#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_DIAGNOSTIC_ASSERT(
      fb_media_she2_is_set_fl_assert_ok(!aFrameLoader ? 1 : 0,
                                        !SharedInfo()->mFrameLoader ? 1 : 0) !=
      0);
  // If the pref is disabled, we still allow evicting the existing entries.
  MOZ_RELEASE_ASSERT(
      fb_media_she2_is_bfcache_release_ok(!aFrameLoader ? 1 : 0,
                                          mozilla::BFCacheInParent() ? 1 : 0) !=
      0);
#else
  MOZ_DIAGNOSTIC_ASSERT(!aFrameLoader || !SharedInfo()->mFrameLoader);
  // If the pref is disabled, we still allow evicting the existing entries.
  MOZ_RELEASE_ASSERT(!aFrameLoader || mozilla::BFCacheInParent());
#endif
  SharedInfo()->SetFrameLoader(aFrameLoader);
  if (aFrameLoader) {
    if (BrowsingContext* bc = aFrameLoader->GetMaybePendingBrowsingContext()) {
      if (BrowserParent* bp = bc->Canonical()->GetBrowserParent()) {
        bp->VisitAll([&](BrowserParent* aBp) { aBp->Deactivated(); });
      }
    }

    // When a new frameloader is stored, try to evict some older
    // frameloaders. Non-SHIP session history has a similar call in
    // nsDocumentViewer::Show.
    nsCOMPtr<nsISHistory> shistory;
    GetShistory(getter_AddRefs(shistory));
    if (shistory) {
      int32_t index = 0;
      shistory->GetIndex(&index);
      shistory->EvictOutOfRangeDocumentViewers(index);
    }
  }
}

nsFrameLoader* SessionHistoryEntry::GetFrameLoader() {
  return SharedInfo()->mFrameLoader;
}

void SessionHistoryEntry::ReplaceInfo(SessionHistoryInfo* aInfo) {
  const RefPtr<SHEntrySharedParentState> oldState = SharedInfo();
  mInfo = std::make_unique<SessionHistoryInfo>(*aInfo);
  SHEntrySharedParentState* newState = SharedInfo();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_replace_same_state(newState == oldState ? 1 : 0)) {
#else
  if (newState == oldState) {
#endif
    return;
  }
  nsCOMPtr<nsISHistory> shistory = do_QueryReferent(oldState->mSHistory);
  NS_ENSURE_SUCCESS_VOID(SetShistory(shistory));
  newState->mDocShellID = oldState->mDocShellID;
  newState->mIsFrameNavigation = oldState->mIsFrameNavigation;
  newState->mDynamicallyCreated = oldState->mDynamicallyCreated;
  mChildren.Clear();
}

already_AddRefed<nsIURI>
SessionHistoryInfo::GetURIOrInheritedForAboutBlankOrSrcdoc() const {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_about_blank_or_srcdoc(
          mURI ? 1 : 0, (mURI && NS_IsAboutBlankOrSrcdoc(mURI)) ? 1 : 0)) {
#else
  if (mURI && NS_IsAboutBlankOrSrcdoc(mURI)) {
#endif
    auto* principal = GetPrincipalToInherit();
    if (principal) {
      return principal->GetURI();
    }
  }
  return do_AddRef(mURI);
}

already_AddRefed<nsIURI>
SessionHistoryEntry::GetURIOrInheritedForAboutBlankOrSrcdoc() const {
  return mInfo->GetURIOrInheritedForAboutBlankOrSrcdoc();
}

already_AddRefed<nsSHistory> SessionHistoryEntry::GetSessionHistory() {
  if (RefPtr<SessionHistoryEntry> rootSHEntry =
          nsSHistory::GetRootSHEntry(this)) {
    return rootSHEntry->GetShistory().downcast<nsSHistory>();
  }
  return nullptr;
}

/* static */
Maybe<PreviousSessionHistoryInfo>
PreviousSessionHistoryInfo::CreateValidatedPreviousEntry(
    SessionHistoryEntry* aCurrentEntry,
    SessionHistoryEntry* aPreviousEntryForActivation,
    Maybe<NavigationType> aNavigationType,
    nsIPrincipal* aPreviousDocumentPrincipal) {
  // https://html.spec.whatwg.org/#update-document-for-history-step-application
  // Step 7 If all the following are true:
  // * previousEntryForActivation is given;
  // * navigationType is non-null; and
  // * navigationType is "reload" or previousEntryForActivation's document is
  //   not document,
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_prev_entry_missing(aPreviousEntryForActivation ? 1 : 0,
                                          aNavigationType ? 1 : 0)) {
    return Nothing();
  }
  bool isReload = *aNavigationType == NavigationType::Reload;
  if (fb_media_she2_is_not_reload_same_doc(
          isReload ? 1 : 0,
          aCurrentEntry->Info().SharesDocumentWith(
              aPreviousEntryForActivation->Info())
              ? 1
              : 0)) {
    return Nothing();
  }
#else
  if (!aPreviousEntryForActivation || !aNavigationType) {
    return Nothing();
  }
  bool isReload = *aNavigationType == NavigationType::Reload;
  if (!isReload && aCurrentEntry->Info().SharesDocumentWith(
                       aPreviousEntryForActivation->Info())) {
    return Nothing();
  }
#endif

  // 7.4 Otherwise, if all the following are true:
  //     navigationType is "replace";
  //     previousEntryForActivation's document state's origin is same origin
  //     with document's origin; and previousEntryForActivation's document's
  //     initial about:blank is false,
  // then set activation's old entry to a new NavigationHistoryEntry in
  // navigation's relevant realm, whose session history entry is
  // previousEntryForActivation.
  // Content also needs this entry for step 7.3; on reload, it is the current
  // entry. The replace-only conditions in step 7.4 are checked in content.
  nsCOMPtr currentURI = aCurrentEntry->GetURIOrInheritedForAboutBlankOrSrcdoc();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_reload_or_same_origin(
          isReload ? 1 : 0, aPreviousDocumentPrincipal ? 1 : 0,
          (aPreviousDocumentPrincipal &&
           aPreviousDocumentPrincipal->IsSameOrigin(currentURI))
              ? 1
              : 0)) {
#else
  if (isReload || (aPreviousDocumentPrincipal &&
                   aPreviousDocumentPrincipal->IsSameOrigin(currentURI))) {
#endif
    return Some(
        PreviousSessionHistoryInfo(aPreviousEntryForActivation->Info()));
  }

  return Some(PreviousSessionHistoryInfo{});
}

/* static */
Maybe<PreviousSessionHistoryInfo>
PreviousSessionHistoryInfo::CreateValidatedPreviousEntry(
    const Document& aCurrentDocument, const Document& aPreviousDocument,
    const SessionHistoryInfo* aPreviousEntryForActivation) {
  // https://html.spec.whatwg.org/#update-document-for-history-step-application
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_same_doc_ptr(
          &aCurrentDocument == &aPreviousDocument ? 1 : 0)) {
    return Nothing();
  }

  // Expose the replaced entry if the documents are same-origin and the
  // previous document is past initial about:blank.
  if (fb_media_she2_is_expose_replaced_entry(
          aPreviousEntryForActivation ? 1 : 0,
          !aPreviousDocument.IsInitialDocument() ? 1 : 0,
          aPreviousDocument.NodePrincipal()->Equals(
              aCurrentDocument.NodePrincipal())
              ? 1
              : 0)) {
#else
  if (&aCurrentDocument == &aPreviousDocument) {
    return Nothing();
  }

  // Expose the replaced entry if the documents are same-origin and the
  // previous document is past initial about:blank.
  if (aPreviousEntryForActivation && !aPreviousDocument.IsInitialDocument() &&
      aPreviousDocument.NodePrincipal()->Equals(
          aCurrentDocument.NodePrincipal())) {
#endif
    return Some(PreviousSessionHistoryInfo(*aPreviousEntryForActivation));
  }
  return Some(PreviousSessionHistoryInfo{});
}

SessionHistoryEntry* SessionHistoryEntry::GetAsSessionHistoryEntry() {
  return this;
}
}  // namespace dom
}  // namespace mozilla

namespace IPC {

void ParamTraits<mozilla::dom::SessionHistoryInfo>::Write(
    IPC::MessageWriter* aWriter,
    const mozilla::dom::SessionHistoryInfo& aParam) {
  nsCOMPtr<nsIInputStream> postData = aParam.GetPostData();

  WriteParam(aWriter, aParam.mURI);
  WriteParam(aWriter, aParam.mOriginalURI);
  WriteParam(aWriter, aParam.mResultPrincipalURI);
  WriteParam(aWriter, aParam.mUnstrippedURI);
  WriteParam(aWriter, aParam.mReferrerInfo);
  WriteParam(aWriter, aParam.mTitle);
  WriteParam(aWriter, aParam.mName);
  WriteParam(aWriter, postData);
  WriteParam(aWriter, aParam.mLoadType);
  WriteParam(aWriter, aParam.mScrollPositionX);
  WriteParam(aWriter, aParam.mScrollPositionY);
  WriteParam(aWriter, aParam.mStateData);
  WriteParam(aWriter, aParam.mSrcdocData);
  WriteParam(aWriter, aParam.mBaseURI);
  WriteParam(aWriter, aParam.mNavigationKey);
  WriteParam(aWriter, aParam.mNavigationId);
  WriteParam(aWriter, aParam.mLoadReplace);
  WriteParam(aWriter, aParam.mURIWasModified);
  WriteParam(aWriter, aParam.mScrollRestorationIsManual);
  WriteParam(aWriter, aParam.mTransient);
  WriteParam(aWriter, aParam.mHasUserInteraction);
  WriteParam(aWriter, aParam.mHasUserActivation);
  WriteParam(aWriter, aParam.mSharedState.Get()->mId);
  WriteParam(aWriter, aParam.mSharedState.Get()->mTriggeringPrincipal);
  WriteParam(aWriter, aParam.mSharedState.Get()->mPrincipalToInherit);
  WriteParam(aWriter,
             aParam.mSharedState.Get()->mPartitionedPrincipalToInherit);
  WriteParam(aWriter, aParam.mSharedState.Get()->mPolicyContainer);
  WriteParam(aWriter, aParam.mSharedState.Get()->mContentType);
  WriteParam(aWriter, aParam.mSharedState.Get()->mLayoutHistoryState);
  WriteParam(aWriter, aParam.mSharedState.Get()->mCacheKey);
  WriteParam(aWriter, aParam.mSharedState.Get()->mIsFrameNavigation);
  WriteParam(aWriter, aParam.mSharedState.Get()->mSaveLayoutState);
  WriteParam(aWriter, aParam.mNavigationAPIState);
}

bool ParamTraits<mozilla::dom::SessionHistoryInfo>::Read(
    IPC::MessageReader* aReader, mozilla::dom::SessionHistoryInfo* aResult) {
  uint64_t sharedId;
  if (!ReadParam(aReader, &aResult->mURI) ||
      !ReadParam(aReader, &aResult->mOriginalURI) ||
      !ReadParam(aReader, &aResult->mResultPrincipalURI) ||
      !ReadParam(aReader, &aResult->mUnstrippedURI) ||
      !ReadParam(aReader, &aResult->mReferrerInfo) ||
      !ReadParam(aReader, &aResult->mTitle) ||
      !ReadParam(aReader, &aResult->mName) ||
      !ReadParam(aReader, &aResult->mPostData) ||
      !ReadParam(aReader, &aResult->mLoadType) ||
      !ReadParam(aReader, &aResult->mScrollPositionX) ||
      !ReadParam(aReader, &aResult->mScrollPositionY) ||
      !ReadParam(aReader, &aResult->mStateData) ||
      !ReadParam(aReader, &aResult->mSrcdocData) ||
      !ReadParam(aReader, &aResult->mBaseURI) ||
      !ReadParam(aReader, &aResult->mNavigationKey) ||
      !ReadParam(aReader, &aResult->mNavigationId) ||
      !ReadParam(aReader, &aResult->mLoadReplace) ||
      !ReadParam(aReader, &aResult->mURIWasModified) ||
      !ReadParam(aReader, &aResult->mScrollRestorationIsManual) ||
      !ReadParam(aReader, &aResult->mTransient) ||
      !ReadParam(aReader, &aResult->mHasUserInteraction) ||
      !ReadParam(aReader, &aResult->mHasUserActivation) ||
      !ReadParam(aReader, &sharedId)) {
    aReader->FatalError("Error reading fields for SessionHistoryInfo");
    return false;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ipc_js_uri_blocked(
          aResult->mURI ? 1 : 0,
          (aResult->mURI && aResult->mURI->SchemeIs("javascript")) ? 1 : 0)) {
#else
  if (aResult->mURI && aResult->mURI->SchemeIs("javascript")) {
#endif
    // Note: Session restore also skips javascript: URIs to avoid hitting this.
    aReader->FatalError("javascript: URIs should not enter session history");
    return false;
  }

  nsCOMPtr<nsIPrincipal> triggeringPrincipal;
  nsCOMPtr<nsIPrincipal> principalToInherit;
  nsCOMPtr<nsIPrincipal> partitionedPrincipalToInherit;
  nsCOMPtr<nsIPolicyContainer> policyContainer;
  nsCString contentType;
  if (!ReadParam(aReader, &triggeringPrincipal) ||
      !ReadParam(aReader, &principalToInherit) ||
      !ReadParam(aReader, &partitionedPrincipalToInherit) ||
      !ReadParam(aReader, &policyContainer) ||
      !ReadParam(aReader, &contentType)) {
    aReader->FatalError("Error reading fields for SessionHistoryInfo");
    return false;
  }

  // We should always see a cloneable input stream passed to SessionHistoryInfo.
  // This is because it will be cloneable when first read in the parent process
  // from the nsHttpChannel (which forces streams to be cloneable), and future
  // streams in content will be wrapped in
  // nsMIMEInputStream(RemoteLazyInputStream) which is also cloneable.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ipc_non_cloneable_post(
          aResult->mPostData ? 1 : 0,
          (aResult->mPostData && NS_InputStreamIsCloneable(aResult->mPostData))
              ? 1
              : 0)) {
#else
  if (aResult->mPostData && !NS_InputStreamIsCloneable(aResult->mPostData)) {
#endif
    aReader->FatalError(
        "Unexpected non-cloneable postData for SessionHistoryInfo");
    return false;
  }

  mozilla::dom::SHEntrySharedParentState* sharedState = nullptr;
  if (XRE_IsParentProcess()) {
    sharedState = mozilla::dom::SHEntrySharedParentState::Lookup(sharedId);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ipc_shared_id_found(sharedState ? 1 : 0)) {
#else
  if (sharedState) {
#endif
    aResult->mSharedState.Set(sharedState);

    // The principals content sent are ignored. They can differ for state that
    // content created, as the parent took those from the document instead.
    MOZ_ASSERT(policyContainer
                   ? PolicyContainer::Equals(
                         PolicyContainer::Cast(policyContainer),
                         PolicyContainer::Cast(
                             aResult->mSharedState.Get()->mPolicyContainer))
                   : !aResult->mSharedState.Get()->mPolicyContainer,
               "We don't expect this to change!");
    MOZ_ASSERT(contentType.Equals(aResult->mSharedState.Get()->mContentType),
               "We don't expect this to change!");
#ifdef MOZ_FIREBLOOD_GECKO
  } else if (fb_media_she2_is_ipc_adopt_child_state(
                 XRE_IsParentProcess() ? 1 : 0)) {
#else
  } else if (!XRE_IsParentProcess()) {
#endif
    aResult->mSharedState.ChangeId(sharedId);
    aResult->mSharedState.Get()->mTriggeringPrincipal =
        triggeringPrincipal.forget();
    aResult->mSharedState.Get()->mPrincipalToInherit =
        principalToInherit.forget();
    aResult->mSharedState.Get()->mPartitionedPrincipalToInherit =
        partitionedPrincipalToInherit.forget();
    aResult->mSharedState.Get()->mPolicyContainer = policyContainer.forget();
    aResult->mSharedState.Get()->mContentType = contentType;
  }
  // Otherwise the parent doesn't know sharedId. It never adopts an id from
  // content: aResult keeps the fresh state it was constructed with, which no
  // document is bound to. Content asks for new state explicitly, see
  // CanonicalBrowsingContext::CreateSharedState.

  if (!ReadParam(aReader, &aResult->mSharedState.Get()->mLayoutHistoryState) ||
      !ReadParam(aReader, &aResult->mSharedState.Get()->mCacheKey) ||
      !ReadParam(aReader, &aResult->mSharedState.Get()->mIsFrameNavigation) ||
      !ReadParam(aReader, &aResult->mSharedState.Get()->mSaveLayoutState) ||
      !ReadParam(aReader, &aResult->mNavigationAPIState)) {
    aReader->FatalError("Error reading fields for SessionHistoryInfo");
    return false;
  }

  return true;
}

IMPLEMENT_IPC_SERIALIZER_WITH_FIELDS(mozilla::dom::PreviousSessionHistoryInfo,
                                     mSameOriginSessionHistoryInfo);

IMPLEMENT_IPC_SERIALIZER_WITH_FIELDS(mozilla::dom::NewSessionHistorySharedState,
                                     mId, mPolicyContainer, mContentType);

IMPLEMENT_IPC_SERIALIZER_WITH_FIELDS(mozilla::dom::LoadingSessionHistoryInfo,
                                     mInfo, mContiguousEntries, mPreviousEntry,
                                     mTriggeringNavigationType, mLoadId,
                                     mLoadIsFromSessionHistory, mOffset,
                                     mLoadingCurrentEntry,
                                     mForceMaybeResetName);

void ParamTraits<nsILayoutHistoryState*>::Write(IPC::MessageWriter* aWriter,
                                                nsILayoutHistoryState* aParam) {
  if (aParam) {
    WriteParam(aWriter, true);
    bool scrollPositionOnly = false;
    nsTArray<nsCString> keys;
    nsTArray<mozilla::PresState> states;
    aParam->GetContents(&scrollPositionOnly, keys, states);
    WriteParam(aWriter, scrollPositionOnly);
    WriteParam(aWriter, keys);
    WriteParam(aWriter, states);
  } else {
    WriteParam(aWriter, false);
  }
}

bool ParamTraits<nsILayoutHistoryState*>::Read(
    IPC::MessageReader* aReader, RefPtr<nsILayoutHistoryState>* aResult) {
  bool hasLayoutHistoryState = false;
  if (!ReadParam(aReader, &hasLayoutHistoryState)) {
    aReader->FatalError("Error reading fields for nsILayoutHistoryState");
    return false;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_she2_is_ipc_has_layout_state(hasLayoutHistoryState ? 1 : 0)) {
#else
  if (hasLayoutHistoryState) {
#endif
    bool scrollPositionOnly = false;
    nsTArray<nsCString> keys;
    nsTArray<mozilla::PresState> states;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_she2_is_ipc_read_fail_pair(
            ReadParam(aReader, &scrollPositionOnly) ? 1 : 0,
            (ReadParam(aReader, &keys) && ReadParam(aReader, &states)) ? 1
                                                                       : 0)) {
      aReader->FatalError("Error reading fields for nsILayoutHistoryState");
      return false;
    }

    if (fb_media_she2_is_ipc_layout_len_mismatch(
            static_cast<uint64_t>(keys.Length()),
            static_cast<uint64_t>(states.Length()))) {
#else
    if (!ReadParam(aReader, &scrollPositionOnly) ||
        !ReadParam(aReader, &keys) || !ReadParam(aReader, &states)) {
      aReader->FatalError("Error reading fields for nsILayoutHistoryState");
      return false;
    }

    if (keys.Length() != states.Length()) {
#endif
      aReader->FatalError("Error reading fields for nsILayoutHistoryState");
      return false;
    }

    *aResult = NS_NewLayoutHistoryState();
    (*aResult)->SetScrollPositionOnly(scrollPositionOnly);
    for (uint32_t i = 0; i < keys.Length(); ++i) {
      mozilla::PresState& state = states[i];
      auto newState = std::make_unique<mozilla::PresState>(state);
      (*aResult)->AddState(keys[i], std::move(newState));
    }
  }
  return true;
}

IMPLEMENT_IPC_SERIALIZER_WITH_FIELDS(mozilla::dom::Wireframe, mCanvasBackground,
                                     mRects);

// Allow sending mozilla::dom::WireframeRectType enums over IPC.
template <>
struct ParamTraits<mozilla::dom::WireframeRectType>
    : public mozilla::dom::WebIDLEnumSerializer<
          mozilla::dom::WireframeRectType> {};

DEFINE_IPC_SERIALIZER_WITH_FIELDS(mozilla::dom::WireframeTaggedRect, mColor,
                                  mType, mX, mY, mWidth, mHeight);

}  // namespace IPC
