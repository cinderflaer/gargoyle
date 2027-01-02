/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/dom/ChildSHistory.h"
#include "mozilla/dom/ChildSHistoryBinding.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/ContentChild.h"
#include "mozilla/dom/ContentFrameMessageManager.h"
#include "mozilla/StaticPrefs_browser.h"
#include "nsIXULRuntime.h"
#include "nsComponentManagerUtils.h"
#include "nsSHistory.h"
#include "nsDocShell.h"
#include "nsXULAppAPI.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif

extern mozilla::LazyLogModule gSHLog;

namespace mozilla {
namespace dom {

ChildSHistory::PendingAsyncHistoryNavigation::PendingAsyncHistoryNavigation(
    ChildSHistory* aHistory, int32_t aOffset, bool aRequireUserInteraction,
    bool aUserActivation)
    : Runnable("PendingAsyncHistoryNavigation"),
      mHistory(aHistory),
      mRequireUserInteraction(aRequireUserInteraction),
      mUserActivation(aUserActivation),
      mOffset(aOffset) {}
ChildSHistory::PendingAsyncHistoryNavigation::PendingAsyncHistoryNavigation(
    ChildSHistory* aHistory, const nsID& aKey,
    BrowsingContext* aBrowsingContext, bool aRequireUserInteraction,
    bool aUserActivation, bool aCheckForCancelation,
    std::function<void(nsresult)>&& aResolver)
    : Runnable("PendingAsyncHistoryNavigation"),
      mHistory(aHistory),
      mRequireUserInteraction(aRequireUserInteraction),
      mUserActivation(aUserActivation),
      mCheckForCancelation(aCheckForCancelation),
      mOffset(std::numeric_limits<int32_t>::max()),
      mKey(Some(aKey)),
      mBrowsingContext(aBrowsingContext),
      mResolver(Some(aResolver)) {}

nsresult ChildSHistory::PendingAsyncHistoryNavigation::Run() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_in_list(isInList() ? 1 : 0)) {
    remove();
    if (fb_media_csh2_is_has_key(mKey ? 1 : 0)) {
#else
  if (isInList()) {
    remove();
    if (mKey) {
#endif
      RefPtr browsingContext = mBrowsingContext;
      mHistory->GotoKey(*mKey, browsingContext, mUserActivation,
                        mCheckForCancelation, *mResolver);
    } else {
      mHistory->Go(mOffset, mRequireUserInteraction, mUserActivation,
                   IgnoreErrors());
    }
  }
  return NS_OK;
}

ChildSHistory::ChildSHistory(BrowsingContext* aBrowsingContext)
    : mBrowsingContext(aBrowsingContext) {}

ChildSHistory::~ChildSHistory() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_dtor_has_hist(mHistory ? 1 : 0)) {
#else
  if (mHistory) {
#endif
    static_cast<nsSHistory*>(mHistory.get())->SetBrowsingContext(nullptr);
  }
}

void ChildSHistory::SetBrowsingContext(BrowsingContext* aBrowsingContext) {
  mBrowsingContext = aBrowsingContext;
}

int32_t ChildSHistory::Count() {
  int32_t length = mLength;
  for (const auto& change : mPendingSHistoryChanges) {
#ifdef MOZ_FIREBLOOD_GECKO
    length = fb_media_csh2_add_delta_i32(length, change.mLengthDelta);
#else
    length += change.mLengthDelta;
#endif
  }
  return length;
}

int32_t ChildSHistory::Index() {
  int32_t index = mIndex;
  for (const auto& change : mPendingSHistoryChanges) {
    index += change.mIndexDelta;
  }
  return index;
}

nsID ChildSHistory::AddPendingHistoryChange() {
  int32_t indexDelta = 1;
#ifdef MOZ_FIREBLOOD_GECKO
  int32_t lengthDelta = fb_media_csh2_calc_len_delta(Index(), indexDelta, Count());
#else
  int32_t lengthDelta = (Index() + indexDelta) - (Count() - 1);
#endif
  return AddPendingHistoryChange(indexDelta, lengthDelta);
}

nsID ChildSHistory::AddPendingHistoryChange(int32_t aIndexDelta,
                                            int32_t aLengthDelta) {
  nsID changeID = nsID::GenerateUUID();
  PendingSHistoryChange change = {changeID, aIndexDelta, aLengthDelta};
  mPendingSHistoryChanges.AppendElement(change);
  return changeID;
}

void ChildSHistory::SetIndexAndLength(uint32_t aIndex, uint32_t aLength,
                                      const nsID& aChangeID) {
  mIndex = aIndex;
  mLength = aLength;
  mPendingSHistoryChanges.RemoveElementsBy(
      [aChangeID](const PendingSHistoryChange& aChange) {
#ifdef MOZ_FIREBLOOD_GECKO
        return fb_media_csh2_is_sh_id_eq(aChange.mChangeID == aChangeID ? 1
                                                                        : 0) !=
               0;
#else
        return aChange.mChangeID == aChangeID;
#endif
      });
}

void ChildSHistory::Reload(uint32_t aReloadFlags, ErrorResult& aRv) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_parent_reload(XRE_IsParentProcess() ? 1 : 0)) {
    nsCOMPtr<nsISHistory> shistory =
        mBrowsingContext->Canonical()->GetSessionHistory();
    if (fb_media_csh2_is_reload_has_sh(shistory ? 1 : 0)) {
#else
  if (XRE_IsParentProcess()) {
    nsCOMPtr<nsISHistory> shistory =
        mBrowsingContext->Canonical()->GetSessionHistory();
    if (shistory) {
#endif
      aRv = shistory->Reload(aReloadFlags);
    }
  } else {
    ContentChild::GetSingleton()->SendHistoryReload(mBrowsingContext,
                                                    aReloadFlags);
  }
}

bool ChildSHistory::CanGo(int32_t aOffset, bool aRequireUserInteraction) {
#ifdef MOZ_FIREBLOOD_GECKO
  int32_t quick = fb_media_sh_can_go(Index(), aOffset, Count(), mHistory ? 1 : 0,
                                     aRequireUserInteraction ? 1 : 0);
  if (quick >= 0) {
    return quick != 0;
  }
  CheckedInt<int32_t> index = Index();
  index += aOffset;
#else
  CheckedInt<int32_t> index = Index();
  index += aOffset;
  if (!index.isValid()) {
    return false;
  }

  if (!mHistory || aOffset >= 0) {
    return index.value() < Count() && index.value() >= 0;
  }

  if (!aRequireUserInteraction) {
    return index.value() >= 0;
  }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_has_history(mHistory ? 1 : 0)) {
    bool canGoBack;
    mHistory->CanGoBackFromEntryAtIndex(Index(), &canGoBack);
    return canGoBack;
  }
  return false;
#else
  bool canGoBack;
  mHistory->CanGoBackFromEntryAtIndex(Index(), &canGoBack);
  return canGoBack;
#endif
}

void ChildSHistory::Go(int32_t aOffset, bool aRequireUserInteraction,
                       bool aUserActivation, ErrorResult& aRv) {
  CheckedInt<int32_t> index = Index();
  MOZ_LOG(
      gSHLog, LogLevel::Debug,
      ("ChildSHistory::Go(%d), current index = %d", aOffset, index.value()));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_bad_req_offset(aRequireUserInteraction ? 1 : 0,
                                      aOffset)) {
#else
  if (aRequireUserInteraction && aOffset != -1 && aOffset != 1) {
#endif
    NS_ERROR(
        "aRequireUserInteraction may only be used with an offset of -1 or 1");
    aRv.Throw(NS_ERROR_INVALID_ARG);
    return;
  }

  while (true) {
    index += aOffset;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_csh2_is_index_valid(index.isValid() ? 1 : 0) == 0) {
#else
    if (!index.isValid()) {
#endif
      aRv.Throw(NS_ERROR_FAILURE);
      return;
    }

    // Check for user interaction if desired, except for the first and last
    // history entries. We compare with >= to account for the case where
    // aOffset >= Count().
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_csh2_is_go_break(
            StaticPrefs::browser_navigation_requireUserInteraction() ? 1 : 0,
            aRequireUserInteraction ? 1 : 0, index.value(), Count())) {
      break;
    }
    if (fb_media_csh2_is_has_ui_at_idx(
            mHistory ? 1 : 0,
            (mHistory && mHistory->HasUserInteractionAtIndex(index.value()))
                ? 1
                : 0)) {
#else
    if (!StaticPrefs::browser_navigation_requireUserInteraction() ||
        !aRequireUserInteraction || index.value() >= Count() - 1 ||
        index.value() <= 0) {
      break;
    }
    if (mHistory && mHistory->HasUserInteractionAtIndex(index.value())) {
#endif
      break;
    }
  }

  GotoIndex(index.value(), aOffset, aRequireUserInteraction, aUserActivation);
}

void ChildSHistory::AsyncGo(int32_t aOffset, bool aRequireUserInteraction,
                            bool aUserActivation) {
  CheckedInt<int32_t> index = Index();
  MOZ_LOG(gSHLog, LogLevel::Debug,
          ("ChildSHistory::AsyncGo(%d), current index = %d", aOffset,
           index.value()));

  RefPtr asyncNav = MakeRefPtr<PendingAsyncHistoryNavigation>(
      this, aOffset, aRequireUserInteraction, aUserActivation);
  mPendingNavigations.insertBack(asyncNav);
  NS_DispatchToCurrentThread(asyncNav.forget());
}

void ChildSHistory::AsyncGo(const nsID& aKey, BrowsingContext* aNavigable,
                            bool aRequireUserInteraction, bool aUserActivation,
                            bool aCheckForCancelation,
                            std::function<void(nsresult)>&& aResolver) {
  CheckedInt<int32_t> index = Index();
  MOZ_LOG_FMT(gSHLog, LogLevel::Debug,
              "ChildSHistory::AsyncGo({}), current index = {}",
              aKey.ToString().get(), index.value());

  RefPtr asyncNav = MakeRefPtr<PendingAsyncHistoryNavigation>(
      this, aKey, aNavigable, aRequireUserInteraction, aUserActivation,
      aCheckForCancelation, std::move(aResolver));
  mPendingNavigations.insertBack(asyncNav);
  NS_DispatchToCurrentThread(asyncNav.forget());
}

void ChildSHistory::GotoIndex(int32_t aIndex, int32_t aOffset,
                              bool aRequireUserInteraction,
                              bool aUserActivation) {
  MOZ_LOG(gSHLog, LogLevel::Debug,
          ("ChildSHistory::GotoIndex(%d, %d), epoch %" PRIu64, aIndex, aOffset,
           mHistoryEpoch));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_not_pending_epoch(mPendingEpoch ? 1 : 0)) {
    mPendingEpoch = true;
    RefPtr<ChildSHistory> self(this);
    NS_DispatchToCurrentThread(
        NS_NewRunnableFunction("UpdateEpochRunnable", [self] {
          self->mHistoryEpoch = fb_media_csh2_inc_epoch_u64(self->mHistoryEpoch);
          self->mPendingEpoch = false;
        }));
  }

  nsCOMPtr<nsISHistory> shistory = mHistory;
  RefPtr<BrowsingContext> bc = mBrowsingContext;
  bc->HistoryGo(
      aOffset, mHistoryEpoch, aRequireUserInteraction, aUserActivation,
      [shistory](Maybe<int32_t>&& aRequestedIndex) {
        // FIXME Should probably only do this for non-fission.
        if (fb_media_csh2_is_set_req_idx(aRequestedIndex.isSome() ? 1 : 0,
                                         shistory ? 1 : 0)) {
          shistory->InternalSetRequestedIndex(aRequestedIndex.value());
        }
      });
#else
  if (!mPendingEpoch) {
    mPendingEpoch = true;
    RefPtr<ChildSHistory> self(this);
    NS_DispatchToCurrentThread(
        NS_NewRunnableFunction("UpdateEpochRunnable", [self] {
          self->mHistoryEpoch++;
          self->mPendingEpoch = false;
        }));
  }

  nsCOMPtr<nsISHistory> shistory = mHistory;
  RefPtr<BrowsingContext> bc = mBrowsingContext;
  bc->HistoryGo(
      aOffset, mHistoryEpoch, aRequireUserInteraction, aUserActivation,
      [shistory](Maybe<int32_t>&& aRequestedIndex) {
        // FIXME Should probably only do this for non-fission.
        if (aRequestedIndex.isSome() && shistory) {
          shistory->InternalSetRequestedIndex(aRequestedIndex.value());
        }
      });
#endif
}

void ChildSHistory::GotoKey(const nsID& aKey, BrowsingContext* aNavigable,
                            bool aUserActivation, bool aCheckForCancelation,
                            const std::function<void(nsresult)>& aResolver) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_go_key_epoch(mPendingEpoch ? 1 : 0)) {
#else
  if (!mPendingEpoch) {
#endif
    mPendingEpoch = true;
    RefPtr<ChildSHistory> self(this);
    NS_DispatchToCurrentThread(
        NS_NewRunnableFunction("UpdateEpochRunnable", [self] {
          self->mHistoryEpoch++;
          self->mPendingEpoch = false;
        }));
  }

  nsCOMPtr<nsISHistory> shistory = mHistory;
  aNavigable->NavigationTraverse(
      aKey, mHistoryEpoch, aUserActivation,
      /* aCheckForCancelation */ aCheckForCancelation,
      [shistory, aResolver](nsresult aResult) { aResolver(aResult); });
}

void ChildSHistory::RemovePendingHistoryNavigations() {
  // Per the spec, this generally shouldn't remove all navigations - it
  // depends if they're in the same document family or not.  We don't do
  // that.  Also with SessionHistoryInParent, this can only abort AsyncGo's
  // that have not yet been sent to the parent - see discussion of point
  // 2.2 in comments in nsDocShell::UpdateURLAndHistory()
  MOZ_LOG(gSHLog, LogLevel::Debug,
          ("ChildSHistory::RemovePendingHistoryNavigations: %zu",
           mPendingNavigations.length()));
  mPendingNavigations.clear();
}

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(ChildSHistory)
  NS_WRAPPERCACHE_INTERFACE_MAP_ENTRY
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(ChildSHistory)
NS_IMPL_CYCLE_COLLECTING_RELEASE(ChildSHistory)

NS_IMPL_CYCLE_COLLECTION_WRAPPERCACHE_CLASS(ChildSHistory)

NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(ChildSHistory)
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_csh2_is_unlink_has_hist(tmp->mHistory ? 1 : 0)) {
#else
  if (tmp->mHistory) {
#endif
    static_cast<nsSHistory*>(tmp->mHistory.get())->SetBrowsingContext(nullptr);
  }
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mBrowsingContext, mHistory)
  NS_IMPL_CYCLE_COLLECTION_UNLINK_PRESERVED_WRAPPER
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(ChildSHistory)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mBrowsingContext, mHistory)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

JSObject* ChildSHistory::WrapObject(JSContext* cx,
                                    JS::Handle<JSObject*> aGivenProto) {
  return ChildSHistory_Binding::Wrap(cx, this, aGivenProto);
}

nsISupports* ChildSHistory::GetParentObject() const {
  return xpc::NativeGlobal(xpc::PrivilegedJunkScope());
}

}  // namespace dom
}  // namespace mozilla
