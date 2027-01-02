/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "RemoteLazyInputStreamChild.h"

#include "RemoteLazyInputStreamThread.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko.h"
#endif

namespace mozilla {

extern mozilla::LazyLogModule gRemoteLazyStreamLog;

RemoteLazyInputStreamChild::RemoteLazyInputStreamChild(const nsID& aID)
    : mID(aID) {}

RemoteLazyInputStreamChild::~RemoteLazyInputStreamChild() = default;

void RemoteLazyInputStreamChild::StreamCreated() {
  size_t count = ++mStreamCount;
  MOZ_LOG(gRemoteLazyStreamLog, LogLevel::Verbose,
          ("Child::StreamCreated %s = %zu", nsIDToCString(mID).get(), count));
}

void RemoteLazyInputStreamChild::StreamConsumed() {
  size_t count = --mStreamCount;
  MOZ_LOG(gRemoteLazyStreamLog, LogLevel::Verbose,
          ("Child::StreamConsumed %s = %zu", nsIDToCString(mID).get(), count));

  // When the count reaches zero, close the underlying actor.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_dom_w90_13_remotela_1(static_cast<int64_t>(count), static_cast<int64_t>(0)) != 0u) {
#else
  if (count == 0) {
#endif
    RefPtr<RemoteLazyInputStreamThread> t = RemoteLazyInputStreamThread::Get();
    if (t) {
      t->Dispatch(
          NS_NewRunnableFunction("RemoteLazyInputStreamChild::StreamConsumed",
                                 [self = RefPtr{this}]() {
                                   if (self->CanSend()) {
                                     self->SendGoodbye();
                                   }
                                 }),
          NS_DISPATCH_FALLIBLE);
    }  // else the xpcom thread shutdown has already started.
  }
}

void RemoteLazyInputStreamChild::ActorDestroy(ActorDestroyReason aReason) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_dom_w92_20_remotela_1(static_cast<int64_t>(mStreamCount), static_cast<int64_t>(0)) != 0u) {
#else
  if (mStreamCount != 0) {
#endif
    NS_WARNING(
        nsPrintfCString("RemoteLazyInputStreamChild disconnected unexpectedly "
                        "(%zu streams remaining)! %p %s",
                        size_t(mStreamCount), this, nsIDToCString(mID).get())
            .get());
  }
}

}  // namespace mozilla
