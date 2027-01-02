/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nsPrefetchService.h"

#include "mozilla/AsyncEventDispatcher.h"
#include "mozilla/CORSMode.h"
#include "mozilla/Components.h"
#include "mozilla/dom/ClientInfo.h"
#include "mozilla/dom/HTMLLinkElement.h"
#include "mozilla/dom/ServiceWorkerDescriptor.h"
#include "mozilla/Preferences.h"
#include "ReferrerInfo.h"

#include "nsIObserverService.h"
#include "nsIWebProgress.h"

#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko/fireblood_gecko.h"
#endif
#include "nsICacheInfoChannel.h"
#include "nsIHttpChannel.h"
#include "nsIHttpProtocolHandler.h"
#include "nsIURL.h"
#include "nsISupportsPriority.h"
#include "nsNetUtil.h"
#include "nsString.h"
#include "nsReadableUtils.h"
#include "nsStreamUtils.h"
#include "prtime.h"
#include "mozilla/Logging.h"
#include "nsIAsyncVerifyRedirectCallback.h"
#include "nsINode.h"
#include "mozilla/dom/Document.h"
#include "nsContentUtils.h"
#include "mozilla/AsyncEventDispatcher.h"
#include "nsICachingChannel.h"
#include "nsHttp.h"

using namespace mozilla;
using namespace mozilla::dom;

//
// To enable logging (see mozilla/Logging.h for full details):
//
//    set MOZ_LOG=nsPrefetch:5
//    set MOZ_LOG_FILE=prefetch.log
//
// this enables LogLevel::Debug level information and places all output in
// the file prefetch.log
//
static LazyLogModule gPrefetchLog("nsPrefetch");

#undef LOG
#define LOG(args) MOZ_LOG(gPrefetchLog, mozilla::LogLevel::Debug, args)

#undef LOG_ENABLED
#define LOG_ENABLED() MOZ_LOG_TEST(gPrefetchLog, mozilla::LogLevel::Debug)

#define PREFETCH_PREF "network.prefetch-next"
#define PARALLELISM_PREF "network.prefetch-next.parallelism"
#define AGGRESSIVE_PREF "network.prefetch-next.aggressive"

//-----------------------------------------------------------------------------
// nsPrefetchNode <public>
//-----------------------------------------------------------------------------

nsPrefetchNode::nsPrefetchNode(nsPrefetchService* aService, nsIURI* aURI,
                               nsIReferrerInfo* aReferrerInfo, nsINode* aSource,
                               nsContentPolicyType aPolicyType, bool aPreload)
    : mURI(aURI),
      mReferrerInfo(aReferrerInfo),
      mPolicyType(aPolicyType),
      mPreload(aPreload),
      mService(aService),
      mChannel(nullptr),
      mBytesRead(0),
      mShouldFireLoadEvent(false) {
  nsWeakPtr source = do_GetWeakReference(aSource);
  mSources.AppendElement(source);
}

nsresult nsPrefetchNode::OpenChannel() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_no_sources_left(mSources.IsEmpty() ? 1 : 0)) {
#else
  if (mSources.IsEmpty()) {
#endif
    // Don't attempt to prefetch if we don't have a source node
    // (which should never happen).
    return NS_ERROR_FAILURE;
  }
  nsCOMPtr<nsINode> source;
  while (!mSources.IsEmpty() &&
         !(source = do_QueryReferent(mSources.ElementAt(0)))) {
    // If source is null remove it.
    // (which should never happen).
    mSources.RemoveElementAt(0);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_source(source ? 1 : 0) == 0) {
#else
  if (!source) {
#endif
    // Don't attempt to prefetch if we don't have a source node
    // (which should never happen).

    return NS_ERROR_FAILURE;
  }
  nsCOMPtr<nsILoadGroup> loadGroup = source->OwnerDoc()->GetDocumentLoadGroup();
  CORSMode corsMode = CORS_NONE;
  if (auto* link = dom::HTMLLinkElement::FromNode(source)) {
    corsMode = link->GetCORSMode();
  }

#ifdef MOZ_FIREBLOOD_GECKO
  uint32_t securityFlags;
  if (fb_media_pf_is_cors_none(static_cast<uint32_t>(corsMode),
                               static_cast<uint32_t>(CORS_NONE)) != 0) {
    securityFlags = nsILoadInfo::SEC_ALLOW_CROSS_ORIGIN_INHERITS_SEC_CONTEXT;
  } else {
    securityFlags = nsILoadInfo::SEC_REQUIRE_CORS_INHERITS_SEC_CONTEXT;
    if (fb_media_pf_is_cors_cred(static_cast<uint32_t>(corsMode),
                                 static_cast<uint32_t>(CORS_USE_CREDENTIALS)) !=
        0) {
      securityFlags |= nsILoadInfo::SEC_COOKIES_INCLUDE;
    }
  }
#else
  uint32_t securityFlags;
  if (corsMode == CORS_NONE) {
    securityFlags = nsILoadInfo::SEC_ALLOW_CROSS_ORIGIN_INHERITS_SEC_CONTEXT;
  } else {
    securityFlags = nsILoadInfo::SEC_REQUIRE_CORS_INHERITS_SEC_CONTEXT;
    if (corsMode == CORS_USE_CREDENTIALS) {
      securityFlags |= nsILoadInfo::SEC_COOKIES_INCLUDE;
    }
  }
#endif
  nsresult rv = NS_NewChannelInternal(
      getter_AddRefs(mChannel), mURI, source, source->NodePrincipal(),
      nullptr,  // aTriggeringPrincipal
      Maybe<ClientInfo>(), Maybe<ServiceWorkerDescriptor>(), securityFlags,
      mPolicyType, source->OwnerDoc()->CookieJarSettings(),
      nullptr,    // aPerformanceStorage
      loadGroup,  // aLoadGroup
      this,       // aCallbacks
#ifdef MOZ_FIREBLOOD_GECKO
      fb_media_pf2_or_bg_only_if_mod(nsIRequest::LOAD_BACKGROUND,
                                     nsICachingChannel::LOAD_ONLY_IF_MODIFIED));
#else
      nsIRequest::LOAD_BACKGROUND | nsICachingChannel::LOAD_ONLY_IF_MODIFIED);
#endif

  NS_ENSURE_SUCCESS(rv, rv);

  // configure HTTP specific stuff
  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(mChannel);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_http_ch(httpChannel ? 1 : 0)) {
#else
  if (httpChannel) {
#endif
    DebugOnly<nsresult> success = httpChannel->SetReferrerInfo(mReferrerInfo);
    MOZ_ASSERT(NS_SUCCEEDED(success));

    // https://fetch.spec.whatwg.org/#http-sec-purpose
    success =
        httpChannel->SetRequestHeader("Sec-Purpose"_ns, "prefetch"_ns, false);
    MOZ_ASSERT(NS_SUCCEEDED(success));

    // A prefetch request's initiator is "prefetch", so it sends the document
    // Accept header regardless of destination.
    // https://fetch.spec.whatwg.org/#fetching (step 12.2)
    nsCOMPtr<nsIHttpProtocolHandler> httpHandler(
        do_GetService(NS_NETWORK_PROTOCOL_CONTRACTID_PREFIX "http"));
    if (httpHandler) {
      nsAutoCString documentAcceptHeader;
      success = httpHandler->GetDocumentAcceptHeader(documentAcceptHeader);
      MOZ_ASSERT(NS_SUCCEEDED(success));

      success = httpChannel->SetRequestHeader("Accept"_ns, documentAcceptHeader,
                                              false);
      MOZ_ASSERT(NS_SUCCEEDED(success));
    }
  }

  // Reduce the priority of prefetch network requests.
  nsCOMPtr<nsISupportsPriority> priorityChannel = do_QueryInterface(mChannel);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_prio_ch(priorityChannel ? 1 : 0)) {
#else
  if (priorityChannel) {
#endif
    priorityChannel->AdjustPriority(nsISupportsPriority::PRIORITY_LOWEST);
  }

  rv = mChannel->AsyncOpen(this);
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_media_pf2_is_open_failed(NS_FAILED(rv) ? 1 : 0) != 0)) {
#else
  if (NS_WARN_IF(NS_FAILED(rv))) {
#endif
    // Drop the ref to the channel, because we don't want to end up with
    // cycles through it.
    mChannel = nullptr;
  }
  return rv;
}

nsresult nsPrefetchNode::CancelChannel(nsresult error) {
  mChannel->Cancel(error);
  mChannel = nullptr;

  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchNode::nsISupports
//-----------------------------------------------------------------------------

NS_IMPL_ISUPPORTS(nsPrefetchNode, nsIRequestObserver, nsIStreamListener,
                  nsIInterfaceRequestor, nsIChannelEventSink,
                  nsIRedirectResultListener)

//-----------------------------------------------------------------------------
// nsPrefetchNode::nsIStreamListener
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchNode::OnStartRequest(nsIRequest* aRequest) {
  nsresult rv;

  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(aRequest, &rv);
  if (NS_FAILED(rv)) return rv;

  // A "cors" response whose CORS check fails is a network error, so it fires
  // the error event. Only an opaque (no-cors) response always fires load: the
  // CORS check is skipped there to avoid leaking cross-origin information.
  // https://fetch.spec.whatwg.org/#concept-http-fetch
  nsCOMPtr<nsILoadInfo> loadInfo = httpChannel->LoadInfo();
#ifdef MOZ_FIREBLOOD_GECKO
  mShouldFireLoadEvent =
      fb_media_pf_is_opaque(static_cast<uint32_t>(loadInfo->GetTainting()),
                            static_cast<uint32_t>(LoadTainting::Opaque)) != 0;
#else
  mShouldFireLoadEvent = loadInfo->GetTainting() == LoadTainting::Opaque;
#endif

  // no need to prefetch http error page
  bool requestSucceeded;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_req_not_ok(
          NS_FAILED(httpChannel->GetRequestSucceeded(&requestSucceeded)) ? 1
                                                                         : 0,
          requestSucceeded ? 1 : 0)) {
#else
  if (NS_FAILED(httpChannel->GetRequestSucceeded(&requestSucceeded)) ||
      !requestSucceeded) {
#endif
    return NS_BINDING_ABORTED;
  }

  nsCOMPtr<nsICacheInfoChannel> cacheInfoChannel =
      do_QueryInterface(aRequest, &rv);
  if (NS_FAILED(rv)) return rv;

  // no need to prefetch a document that is already in the cache
  bool fromCache;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_from_cache_ok(
          NS_SUCCEEDED(cacheInfoChannel->IsFromCache(&fromCache)) ? 1 : 0,
          fromCache ? 1 : 0)) {
    LOG(("document is already in the cache; canceling prefetch\n"));
    // Cancelled, but still fire load only if the channel succeeded. A failure
    // status (e.g. a failed CORS check) is a network error and fires error.
    nsresult status;
    if (fb_media_pf2_is_both_ok(NS_SUCCEEDED(aRequest->GetStatus(&status)) ? 1
                                                                           : 0,
                                NS_SUCCEEDED(status) ? 1 : 0)) {
      mShouldFireLoadEvent = true;
    }
#else
  if (NS_SUCCEEDED(cacheInfoChannel->IsFromCache(&fromCache)) && fromCache) {
    LOG(("document is already in the cache; canceling prefetch\n"));
    // Cancelled, but still fire load only if the channel succeeded. A failure
    // status (e.g. a failed CORS check) is a network error and fires error.
    nsresult status;
    if (NS_SUCCEEDED(aRequest->GetStatus(&status)) && NS_SUCCEEDED(status)) {
      mShouldFireLoadEvent = true;
    }
#endif
    return NS_BINDING_ABORTED;
  }

  uint32_t expTime;
  if (NS_SUCCEEDED(cacheInfoChannel->GetCacheTokenExpirationTime(&expTime))) {
    // expTime == 0 means the response has a MustValidate directive (no-cache,
    // no-store, Expires in past). These cannot be reused from cache so we
    // cancel to avoid wasting bandwidth. Responses with no explicit cache
    // headers get expTime = now (non-zero) and are handled by ForceValidFor
    // in nsHttpChannel (bug 1527334).
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_pf_must_validate(expTime) != 0) {
#else
    if (expTime == 0) {
#endif
      LOG(("document cannot be reused from cache; canceling prefetch\n"));
      return NS_BINDING_ABORTED;
    }
  }

  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchNode::OnDataAvailable(nsIRequest* aRequest, nsIInputStream* aStream,
                                uint64_t aOffset, uint32_t aCount) {
  uint32_t bytesRead = 0;
  aStream->ReadSegments(NS_DiscardSegment, nullptr, aCount, &bytesRead);
#ifdef MOZ_FIREBLOOD_GECKO
  mBytesRead =
      fb_media_pf2_add_bytes_read(mBytesRead, static_cast<int64_t>(bytesRead));
#else
  mBytesRead += bytesRead;
#endif
  LOG(("prefetched %u bytes [offset=%" PRIu64 "]\n", bytesRead, aOffset));
  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchNode::OnStopRequest(nsIRequest* aRequest, nsresult aStatus) {
  LOG(("done prefetching [status=%" PRIx32 "]\n",
       static_cast<uint32_t>(aStatus)));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_prefetch_need_len(mBytesRead, static_cast<uint32_t>(aStatus),
                                 static_cast<uint32_t>(NS_OK)) != 0 &&
      mChannel) {
#else
  if (mBytesRead == 0 && aStatus == NS_OK && mChannel) {
#endif
    // we didn't need to read (because LOAD_ONLY_IF_MODIFIED was
    // specified), but the object should report loadedSize as if it
    // did.
    mChannel->GetContentLength(&mBytesRead);
  }

  mService->NotifyLoadCompleted(this);
#ifdef MOZ_FIREBLOOD_GECKO
  mService->DispatchEvent(
      this, fb_media_pf_should_fire_load(mShouldFireLoadEvent ? 1 : 0,
                                         NS_SUCCEEDED(aStatus) ? 1 : 0) != 0);
#else
  mService->DispatchEvent(this, mShouldFireLoadEvent || NS_SUCCEEDED(aStatus));
#endif
  mService->RemoveNodeAndMaybeStartNextPrefetchURI(this);
  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchNode::nsIInterfaceRequestor
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchNode::GetInterface(const nsIID& aIID, void** aResult) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_iid_eq(aIID.Equals(NS_GET_IID(nsIChannelEventSink)) ? 1
                                                                          : 0)) {
#else
  if (aIID.Equals(NS_GET_IID(nsIChannelEventSink))) {
#endif
    NS_ADDREF_THIS();
    *aResult = static_cast<nsIChannelEventSink*>(this);
    return NS_OK;
  }

  if (aIID.Equals(NS_GET_IID(nsIRedirectResultListener))) {
    NS_ADDREF_THIS();
    *aResult = static_cast<nsIRedirectResultListener*>(this);
    return NS_OK;
  }

  return NS_ERROR_NO_INTERFACE;
}

//-----------------------------------------------------------------------------
// nsPrefetchNode::nsIChannelEventSink
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchNode::AsyncOnChannelRedirect(
    nsIChannel* aOldChannel, nsIChannel* aNewChannel, uint32_t aFlags,
    nsIAsyncVerifyRedirectCallback* callback) {
  nsCOMPtr<nsIURI> newURI;
  nsresult rv = aNewChannel->GetURI(getter_AddRefs(newURI));
  if (NS_FAILED(rv)) return rv;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_not_http(net::SchemeIsHttpOrHttps(newURI) ? 1 : 0)) {
#else
  if (!net::SchemeIsHttpOrHttps(newURI)) {
#endif
    LOG(("rejected: URL is not of type http/https\n"));
    return NS_ERROR_ABORT;
  }

  // HTTP request headers are not automatically forwarded to the new channel.
  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(aNewChannel);
  NS_ENSURE_STATE(httpChannel);

  // https://fetch.spec.whatwg.org/#http-sec-purpose
  rv = httpChannel->SetRequestHeader("Sec-Purpose"_ns, "prefetch"_ns, false);
  MOZ_ASSERT(NS_SUCCEEDED(rv));

  // Assign to mChannel after we get notification about success of the
  // redirect in OnRedirectResult.
  mRedirectChannel = aNewChannel;

  callback->OnRedirectVerifyCallback(NS_OK);
  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchNode::nsIRedirectResultListener
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchNode::OnRedirectResult(nsresult status) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_redir_commit(NS_SUCCEEDED(status) ? 1 : 0,
                                   mRedirectChannel ? 1 : 0))
    mChannel = mRedirectChannel;
#else
  if (NS_SUCCEEDED(status) && mRedirectChannel) mChannel = mRedirectChannel;
#endif

  mRedirectChannel = nullptr;

  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchService <public>
//-----------------------------------------------------------------------------

nsPrefetchService::nsPrefetchService()
    : mMaxParallelism(6),
      mStopCount(0),
      mPrefetchDisabled(true),
      mAggressive(false) {}

nsPrefetchService::~nsPrefetchService() {
  Preferences::RemoveObserver(this, PREFETCH_PREF);
  Preferences::RemoveObserver(this, PARALLELISM_PREF);
  Preferences::RemoveObserver(this, AGGRESSIVE_PREF);
  // cannot reach destructor if prefetch in progress (listener owns reference
  // to this service)
  EmptyPrefetchQueue();
}

nsresult nsPrefetchService::Init() {
  nsresult rv;

  // read prefs and hook up pref observer
  mPrefetchDisabled = !Preferences::GetBool(PREFETCH_PREF, !mPrefetchDisabled);
  Preferences::AddWeakObserver(this, PREFETCH_PREF);

  mMaxParallelism = Preferences::GetInt(PARALLELISM_PREF, mMaxParallelism);
#ifdef MOZ_FIREBLOOD_GECKO
  mMaxParallelism = fb_media_pf_clamp_parallelism(mMaxParallelism);
#else
  if (mMaxParallelism < 1) {
    mMaxParallelism = 1;
  }
#endif
  Preferences::AddWeakObserver(this, PARALLELISM_PREF);

  mAggressive = Preferences::GetBool(AGGRESSIVE_PREF, false);
  Preferences::AddWeakObserver(this, AGGRESSIVE_PREF);

  // Observe xpcom-shutdown event
  nsCOMPtr<nsIObserverService> observerService =
      mozilla::services::GetObserverService();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_observer_svc(observerService ? 1 : 0) == 0)
    return NS_ERROR_FAILURE;
#else
  if (!observerService) return NS_ERROR_FAILURE;
#endif

  rv = observerService->AddObserver(this, NS_XPCOM_SHUTDOWN_OBSERVER_ID, true);
  NS_ENSURE_SUCCESS(rv, rv);

  if (!mPrefetchDisabled) {
    AddProgressListener();
  }

  return NS_OK;
}

void nsPrefetchService::RemoveNodeAndMaybeStartNextPrefetchURI(
    nsPrefetchNode* aFinished) {
  if (aFinished) {
    mCurrentNodes.RemoveElement(aFinished);
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_can_process_next(mStopCount, mAggressive ? 1 : 0) != 0) {
#else
  if (!mStopCount || mAggressive) {
#endif
    ProcessNextPrefetchURI();
  }
}

void nsPrefetchService::ProcessNextPrefetchURI() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_at_parallel_limit(static_cast<uint64_t>(mCurrentNodes.Length()),
                                    static_cast<uint32_t>(mMaxParallelism)) !=
      0) {
#else
  if (mCurrentNodes.Length() >= static_cast<uint32_t>(mMaxParallelism)) {
#endif
    // We already have enough prefetches going on, so hold off
    // for now.
    return;
  }

  nsresult rv;

  do {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_pf2_is_queue_empty(mPrefetchQueue.empty() ? 1 : 0)) {
#else
    if (mPrefetchQueue.empty()) {
#endif
      break;
    }
    RefPtr<nsPrefetchNode> node = std::move(mPrefetchQueue.front());
    mPrefetchQueue.pop_front();

    LOG(("ProcessNextPrefetchURI [%s]\n",
         node->mURI->GetSpecOrDefault().get()));

    //
    // if opening the channel fails (e.g. security check returns an error),
    // send an error event and then just skip to the next uri
    //
    rv = node->OpenChannel();
    if (NS_SUCCEEDED(rv)) {
      mCurrentNodes.AppendElement(node);
    } else {
      DispatchEvent(node, false);
    }
  } while (NS_FAILED(rv));
}

void nsPrefetchService::NotifyLoadRequested(nsPrefetchNode* node) {
  nsCOMPtr<nsIObserverService> observerService =
      mozilla::services::GetObserverService();
  if (!observerService) return;

  observerService->NotifyObservers(
      static_cast<nsIStreamListener*>(node),
      (node->mPreload) ? "preload-load-requested" : "prefetch-load-requested",
      nullptr);
}

void nsPrefetchService::NotifyLoadCompleted(nsPrefetchNode* node) {
  nsCOMPtr<nsIObserverService> observerService =
      mozilla::services::GetObserverService();
  if (!observerService) return;

  observerService->NotifyObservers(
      static_cast<nsIStreamListener*>(node),
      (node->mPreload) ? "preload-load-completed" : "prefetch-load-completed",
      nullptr);
}

void nsPrefetchService::DispatchEvent(nsPrefetchNode* node, bool aSuccess) {
  for (uint32_t i = 0; i < node->mSources.Length(); i++) {
    nsCOMPtr<nsINode> domNode = do_QueryReferent(node->mSources.ElementAt(i));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_pf2_is_node_in_doc(
            domNode ? 1 : 0, (domNode && domNode->IsInComposedDoc()) ? 1 : 0)) {
#else
    if (domNode && domNode->IsInComposedDoc()) {
#endif
      // We don't dispatch synchronously since |node| might be in a DocGroup
      // that we're not allowed to touch. (Our network request happens in the
      // DocGroup of one of the mSources nodes--not necessarily this one).
      RefPtr dispatcher = MakeRefPtr<AsyncEventDispatcher>(
          domNode, aSuccess ? u"load"_ns : u"error"_ns, CanBubble::eNo);
      dispatcher->RequireNodeInDocument();
      dispatcher->PostDOMEvent();
    }
  }
}

//-----------------------------------------------------------------------------
// nsPrefetchService <private>
//-----------------------------------------------------------------------------

void nsPrefetchService::AddProgressListener() {
  // Register as an observer for the document loader
  nsCOMPtr<nsIWebProgress> progress = components::DocLoader::Service();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_progress(progress ? 1 : 0))
    progress->AddProgressListener(this, nsIWebProgress::NOTIFY_STATE_DOCUMENT);
#else
  if (progress)
    progress->AddProgressListener(this, nsIWebProgress::NOTIFY_STATE_DOCUMENT);
#endif
}

void nsPrefetchService::RemoveProgressListener() {
  // Register as an observer for the document loader
  nsCOMPtr<nsIWebProgress> progress = components::DocLoader::Service();
  if (progress) progress->RemoveProgressListener(this);
}

nsresult nsPrefetchService::EnqueueURI(nsIURI* aURI,
                                       nsIReferrerInfo* aReferrerInfo,
                                       nsINode* aSource,
                                       nsPrefetchNode** aNode) {
  RefPtr node = MakeRefPtr<nsPrefetchNode>(this, aURI, aReferrerInfo, aSource,
                                           nsIContentPolicy::TYPE_OTHER, false);
  mPrefetchQueue.push_back(node);
  node.forget(aNode);
  return NS_OK;
}

void nsPrefetchService::EmptyPrefetchQueue() {
  while (!mPrefetchQueue.empty()) {
    mPrefetchQueue.pop_back();
  }
}

void nsPrefetchService::StartPrefetching() {
  //
  // at initialization time we might miss the first DOCUMENT START
  // notification, so we have to be careful to avoid letting our
  // stop count go negative.
  //
#ifdef MOZ_FIREBLOOD_GECKO
  mStopCount = fb_media_pf_stop_cnt_dec(mStopCount);
#else
  if (mStopCount > 0) mStopCount--;
#endif

  LOG(("StartPrefetching [stopcount=%d]\n", mStopCount));

  // only start prefetching after we've received enough DOCUMENT
  // STOP notifications.  we do this inorder to defer prefetching
  // until after all sub-frames have finished loading.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_is_stop_cnt_zero(mStopCount) != 0) {
    while (fb_media_pf_can_start_prefetch(
               mPrefetchQueue.empty() ? 1 : 0,
               static_cast<uint64_t>(mCurrentNodes.Length()),
               static_cast<uint32_t>(mMaxParallelism)) != 0) {
#else
  if (!mStopCount) {
    while (!mPrefetchQueue.empty() &&
           mCurrentNodes.Length() < static_cast<uint32_t>(mMaxParallelism)) {
#endif
      ProcessNextPrefetchURI();
    }
  }
}

void nsPrefetchService::StopPrefetching() {
  mStopCount++;

  LOG(("StopPrefetching [stopcount=%d]\n", mStopCount));

  // When we start a load, we need to stop all prefetches that has been
  // added by the old load, therefore call StopAll only at the moment we
  // switch to a new page load (i.e. mStopCount == 1).
  // TODO: do not stop prefetches that are relevant for the new load.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_should_stop_all(mStopCount) != 0) {
#else
  if (mStopCount == 1) {
#endif
    StopAll();
  }
}

void nsPrefetchService::StopCurrentPrefetchsPreloads(bool aPreload) {
  for (int32_t i = mCurrentNodes.Length() - 1; i >= 0; --i) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_pf_match_preload(mCurrentNodes[i]->mPreload ? 1 : 0,
                                  aPreload ? 1 : 0) != 0) {
#else
    if (mCurrentNodes[i]->mPreload == aPreload) {
#endif
      mCurrentNodes[i]->CancelChannel(NS_BINDING_ABORTED);
      mCurrentNodes.RemoveElementAt(i);
    }
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_clear_queue(aPreload ? 1 : 0) != 0) {
#else
  if (!aPreload) {
#endif
    EmptyPrefetchQueue();
  }
}

void nsPrefetchService::StopAll() {
  for (uint32_t i = 0; i < mCurrentNodes.Length(); ++i) {
    mCurrentNodes[i]->CancelChannel(NS_BINDING_ABORTED);
  }
  mCurrentNodes.Clear();
  EmptyPrefetchQueue();
}

nsresult nsPrefetchService::CheckURIScheme(nsIURI* aURI,
                                           nsIReferrerInfo* aReferrerInfo) {
  //
  // XXX we should really be asking the protocol handler if it supports
  // caching, so we can determine if there is any value to prefetching.
  // for now, we'll only prefetch http and https links since we know that's
  // the most common case.
  //
  if (!net::SchemeIsHttpOrHttps(aURI)) {
    LOG(("rejected: URL is not of type http/https\n"));
    return NS_ERROR_ABORT;
  }

  //
  // the referrer URI must be http:
  //
  nsCOMPtr<nsIURI> referrer = aReferrerInfo->GetOriginalReferrer();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_has_referrer(referrer ? 1 : 0) == 0) {
#else
  if (!referrer) {
#endif
    return NS_ERROR_ABORT;
  }

  if (!net::SchemeIsHttpOrHttps(referrer)) {
    LOG(("rejected: referrer URL is neither http nor https\n"));
    return NS_ERROR_ABORT;
  }

  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchService::nsISupports
//-----------------------------------------------------------------------------

NS_IMPL_ISUPPORTS(nsPrefetchService, nsIPrefetchService, nsIWebProgressListener,
                  nsIObserver, nsISupportsWeakReference)

//-----------------------------------------------------------------------------
// nsPrefetchService::nsIPrefetchService
//-----------------------------------------------------------------------------

nsresult nsPrefetchService::Prefetch(nsIURI* aURI,
                                     nsIReferrerInfo* aReferrerInfo,
                                     nsINode* aSource, bool aExplicit) {
  NS_ENSURE_ARG_POINTER(aURI);
  NS_ENSURE_ARG_POINTER(aReferrerInfo);

  LOG(("PrefetchURI [%s]\n", aURI->GetSpecOrDefault().get()));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_disabled_flag(mPrefetchDisabled ? 1 : 0)) {
#else
  if (mPrefetchDisabled) {
#endif
    LOG(("rejected: prefetch service is disabled\n"));
    return NS_ERROR_ABORT;
  }

  nsresult rv = CheckURIScheme(aURI, aReferrerInfo);
  if (NS_FAILED(rv)) {
    return rv;
  }

  // XXX we might want to either leverage nsIProtocolHandler::protocolFlags
  // or possibly nsIRequest::loadFlags to determine if this URI should be
  // prefetched.
  //

  // skip URLs that contain query strings, except URLs for which prefetching
  // has been explicitly requested.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf_need_query_check(aExplicit ? 1 : 0) != 0) {
    nsCOMPtr<nsIURL> url(do_QueryInterface(aURI, &rv));
    if (NS_FAILED(rv)) return rv;
    nsAutoCString query;
    rv = url->GetQuery(query);
    if (fb_media_pf_query_invalid(NS_FAILED(rv) ? 1 : 0,
                                  query.IsEmpty() ? 1 : 0) != 0) {
#else
  if (!aExplicit) {
    nsCOMPtr<nsIURL> url(do_QueryInterface(aURI, &rv));
    if (NS_FAILED(rv)) return rv;
    nsAutoCString query;
    rv = url->GetQuery(query);
    if (NS_FAILED(rv) || !query.IsEmpty()) {
#endif
      LOG(("rejected: URL has a query string\n"));
      return NS_ERROR_ABORT;
    }
  }

  //
  // Check whether it is being prefetched.
  //
  for (uint32_t i = 0; i < mCurrentNodes.Length(); ++i) {
    bool equals;
    if (NS_SUCCEEDED(mCurrentNodes[i]->mURI->Equals(aURI, &equals)) && equals) {
      nsWeakPtr source = do_GetWeakReference(aSource);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_media_pf_is_no_index(
              static_cast<uint64_t>(mCurrentNodes[i]->mSources.IndexOf(source)),
              static_cast<uint64_t>(mCurrentNodes[i]->mSources.NoIndex)) != 0) {
#else
      if (mCurrentNodes[i]->mSources.IndexOf(source) ==
          mCurrentNodes[i]->mSources.NoIndex) {
#endif
        LOG(
            ("URL is already being prefetched, add a new reference "
             "document\n"));
        mCurrentNodes[i]->mSources.AppendElement(source);
        return NS_OK;
      } else {
        LOG(("URL is already being prefetched by this document"));
        return NS_ERROR_ABORT;
      }
    }
  }

  //
  // Check whether it is on the prefetch queue.
  //
  for (const auto& node : mPrefetchQueue) {
    bool equals;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_media_pf2_is_uri_equals_ok(
            NS_SUCCEEDED(node->mURI->Equals(aURI, &equals)) ? 1 : 0,
            equals ? 1 : 0)) {
      nsWeakPtr source = do_GetWeakReference(aSource);
      if (fb_media_pf2_is_idx_missing_u64(
              static_cast<uint64_t>(node->mSources.IndexOf(source)),
              static_cast<uint64_t>(node->mSources.NoIndex))) {
#else
    if (NS_SUCCEEDED(node->mURI->Equals(aURI, &equals)) && equals) {
      nsWeakPtr source = do_GetWeakReference(aSource);
      if (node->mSources.IndexOf(source) == node->mSources.NoIndex) {
#endif
        LOG(
            ("URL is already being prefetched, add a new reference "
             "document\n"));
        node->mSources.AppendElement(do_GetWeakReference(aSource));
        return NS_OK;
      }
      LOG(("URL is already being prefetched by this document"));
      return NS_ERROR_ABORT;
    }
  }

  RefPtr<nsPrefetchNode> enqueuedNode;
  rv = EnqueueURI(aURI, aReferrerInfo, aSource, getter_AddRefs(enqueuedNode));
  NS_ENSURE_SUCCESS(rv, rv);

  NotifyLoadRequested(enqueuedNode);

  // if there are no pages loading, kick off the request immediately
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_media_pf2_is_kick_off_now(mStopCount, mAggressive ? 1 : 0)) {
#else
  if (!mStopCount || mAggressive) {
#endif
    ProcessNextPrefetchURI();
  }

  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::CancelPrefetchPreloadURI(nsIURI* aURI, nsINode* aSource) {
  NS_ENSURE_ARG_POINTER(aURI);
  LOG(("CancelPrefetchURI [%s]\n", aURI->GetSpecOrDefault().get()));

  //
  // look in current prefetches
  //
  for (uint32_t i = 0; i < mCurrentNodes.Length(); ++i) {
    bool equals;
    if (NS_SUCCEEDED(mCurrentNodes[i]->mURI->Equals(aURI, &equals)) && equals) {
      nsWeakPtr source = do_GetWeakReference(aSource);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_media_pf2_is_idx_found_u64(
              static_cast<uint64_t>(mCurrentNodes[i]->mSources.IndexOf(source)),
              static_cast<uint64_t>(mCurrentNodes[i]->mSources.NoIndex))) {
#else
      if (mCurrentNodes[i]->mSources.IndexOf(source) !=
          mCurrentNodes[i]->mSources.NoIndex) {
#endif
        mCurrentNodes[i]->mSources.RemoveElement(source);
        if (mCurrentNodes[i]->mSources.IsEmpty()) {
          mCurrentNodes[i]->CancelChannel(NS_BINDING_ABORTED);
          mCurrentNodes.RemoveElementAt(i);
        }
        return NS_OK;
      }
      return NS_ERROR_FAILURE;
    }
  }

  //
  // look into the prefetch queue
  //
  for (auto nodeIt = mPrefetchQueue.begin(); nodeIt != mPrefetchQueue.end();
       nodeIt++) {
    bool equals;
    RefPtr<nsPrefetchNode> node = nodeIt->get();
    if (NS_SUCCEEDED(node->mURI->Equals(aURI, &equals)) && equals) {
      nsWeakPtr source = do_GetWeakReference(aSource);
      if (node->mSources.IndexOf(source) != node->mSources.NoIndex) {
#ifdef DEBUG
        int32_t inx = node->mSources.IndexOf(source);
        nsCOMPtr<nsINode> domNode =
            do_QueryReferent(node->mSources.ElementAt(inx));
        MOZ_ASSERT(domNode);
#endif

        node->mSources.RemoveElement(source);
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_media_pf2_is_not_found_err(node->mSources.IsEmpty() ? 1 : 0) == 0) {
#else
        if (node->mSources.IsEmpty()) {
#endif
          mPrefetchQueue.erase(nodeIt);
        }
        return NS_OK;
      }
      return NS_ERROR_FAILURE;
    }
  }

  // not found!
  return NS_ERROR_FAILURE;
}

NS_IMETHODIMP
nsPrefetchService::PrefetchURI(nsIURI* aURI, nsIReferrerInfo* aReferrerInfo,
                               nsINode* aSource, bool aExplicit) {
  return Prefetch(aURI, aReferrerInfo, aSource, aExplicit);
}

NS_IMETHODIMP
nsPrefetchService::HasMoreElements(bool* aHasMore) {
#ifdef MOZ_FIREBLOOD_GECKO
  *aHasMore = fb_media_pf_has_more(static_cast<uint64_t>(mCurrentNodes.Length()),
                                   mPrefetchQueue.empty() ? 1 : 0) != 0;
#else
  *aHasMore = (mCurrentNodes.Length() || !mPrefetchQueue.empty());
#endif
  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchService::nsIWebProgressListener
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchService::OnProgressChange(nsIWebProgress* aProgress,
                                    nsIRequest* aRequest,
                                    int32_t curSelfProgress,
                                    int32_t maxSelfProgress,
                                    int32_t curTotalProgress,
                                    int32_t maxTotalProgress) {
  MOZ_ASSERT_UNREACHABLE("notification excluded in AddProgressListener(...)");
  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::OnStateChange(nsIWebProgress* aWebProgress,
                                 nsIRequest* aRequest,
                                 uint32_t progressStateFlags,
                                 nsresult aStatus) {
#ifdef MOZ_FIREBLOOD_GECKO
  int32_t action = fb_media_prefetch_doc_action(
      progressStateFlags, STATE_IS_DOCUMENT, STATE_STOP, STATE_START);
  if (action > 0)
    StartPrefetching();
  else if (action < 0)
    StopPrefetching();
#else
  if (progressStateFlags & STATE_IS_DOCUMENT) {
    if (progressStateFlags & STATE_STOP)
      StartPrefetching();
    else if (progressStateFlags & STATE_START)
      StopPrefetching();
  }
#endif

  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::OnLocationChange(nsIWebProgress* aWebProgress,
                                    nsIRequest* aRequest, nsIURI* location,
                                    uint32_t aFlags) {
  MOZ_ASSERT_UNREACHABLE("notification excluded in AddProgressListener(...)");
  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::OnStatusChange(nsIWebProgress* aWebProgress,
                                  nsIRequest* aRequest, nsresult aStatus,
                                  const char16_t* aMessage) {
  MOZ_ASSERT_UNREACHABLE("notification excluded in AddProgressListener(...)");
  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::OnSecurityChange(nsIWebProgress* aWebProgress,
                                    nsIRequest* aRequest, uint32_t aState) {
  MOZ_ASSERT_UNREACHABLE("notification excluded in AddProgressListener(...)");
  return NS_OK;
}

NS_IMETHODIMP
nsPrefetchService::OnContentBlockingEvent(nsIWebProgress* aWebProgress,
                                          nsIRequest* aRequest,
                                          uint32_t aEvent) {
  MOZ_ASSERT_UNREACHABLE("notification excluded in AddProgressListener(...)");
  return NS_OK;
}

//-----------------------------------------------------------------------------
// nsPrefetchService::nsIObserver
//-----------------------------------------------------------------------------

NS_IMETHODIMP
nsPrefetchService::Observe(nsISupports* aSubject, const char* aTopic,
                           const char16_t* aData) {
  LOG(("nsPrefetchService::Observe [topic=%s]\n", aTopic));

  if (!strcmp(aTopic, NS_XPCOM_SHUTDOWN_OBSERVER_ID)) {
    StopAll();
    mPrefetchDisabled = true;
  } else if (!strcmp(aTopic, NS_PREFBRANCH_PREFCHANGE_TOPIC_ID)) {
    const nsCString converted = NS_ConvertUTF16toUTF8(aData);
    const char* pref = converted.get();
    if (!strcmp(pref, PREFETCH_PREF)) {
      if (Preferences::GetBool(PREFETCH_PREF, false)) {
        if (mPrefetchDisabled) {
          LOG(("enabling prefetching\n"));
          mPrefetchDisabled = false;
          AddProgressListener();
        }
      } else {
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_media_pf2_is_enabled_flag(mPrefetchDisabled ? 1 : 0)) {
#else
        if (!mPrefetchDisabled) {
#endif
          LOG(("disabling prefetching\n"));
          StopCurrentPrefetchsPreloads(false);
          mPrefetchDisabled = true;
          RemoveProgressListener();
        }
      }
    } else if (!strcmp(pref, PARALLELISM_PREF)) {
      mMaxParallelism = Preferences::GetInt(PARALLELISM_PREF, mMaxParallelism);
      if (mMaxParallelism < 1) {
        mMaxParallelism = 1;
      }
      // If our parallelism has increased, go ahead and kick off enough
      // prefetches to fill up our allowance. If we're now over our
      // allowance, we'll just silently let some of them finish to get
      // back below our limit.
#ifdef MOZ_FIREBLOOD_GECKO
      while (fb_media_pf2_is_can_kick_more(
          mStopCount, mAggressive ? 1 : 0, mPrefetchQueue.empty() ? 1 : 0,
          static_cast<uint64_t>(mCurrentNodes.Length()),
          static_cast<uint64_t>(mMaxParallelism))) {
#else
      while ((!mStopCount || mAggressive) && !mPrefetchQueue.empty() &&
             mCurrentNodes.Length() < static_cast<uint32_t>(mMaxParallelism)) {
#endif
        ProcessNextPrefetchURI();
      }
    } else if (!strcmp(pref, AGGRESSIVE_PREF)) {
      mAggressive = Preferences::GetBool(AGGRESSIVE_PREF, false);
      // in aggressive mode, start prefetching immediately
      if (mAggressive) {
#ifdef MOZ_FIREBLOOD_GECKO
        while (fb_media_pf2_is_aggr_can_start(
            mStopCount, mPrefetchQueue.empty() ? 1 : 0,
            static_cast<uint64_t>(mCurrentNodes.Length()),
            static_cast<uint64_t>(mMaxParallelism))) {
#else
        while (mStopCount && !mPrefetchQueue.empty() &&
               mCurrentNodes.Length() <
                   static_cast<uint32_t>(mMaxParallelism)) {
#endif
          ProcessNextPrefetchURI();
        }
      }
    }
  }

  return NS_OK;
}

// vim: ts=4 sw=2 expandtab
