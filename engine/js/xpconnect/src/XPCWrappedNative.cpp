/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Wrapper object for reflecting native xpcom objects into JavaScript. */

#include "mozilla/DeferredFinalize.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko.h"
#endif
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/Likely.h"
#include "mozilla/ProfilerLabels.h"
#include "mozilla/Sprintf.h"

#include <algorithm>
#include <new>
#include <stdint.h>

#include "AccessCheck.h"
#include "jsfriendapi.h"
#include "nsContentUtils.h"
#include "nsCycleCollectionNoteRootCallback.h"
#include "nsWrapperCacheInlines.h"
#include "WrapperFactory.h"
#include "XPCLog.h"
#include "XPCMaps.h"
#include "xpcprivate.h"
#include "XrayWrapper.h"

#include "js/Array.h"                   // JS::GetArrayLength, JS::IsArrayObject
#include "js/experimental/TypedData.h"  // JS_GetTypedArrayLength, JS_IsTypedArrayObject
#include "js/MemoryFunctions.h"
#include "js/Object.h"  // JS::GetPrivate, JS::SetPrivate, JS::SetReservedSlot
#include "js/Printf.h"
#include "js/PropertyAndElement.h"  // JS_GetProperty, JS_GetPropertyById, JS_SetProperty, JS_SetPropertyById

using namespace xpc;
using namespace mozilla;
using namespace mozilla::dom;
using namespace JS;

/***************************************************************************/

NS_IMPL_CYCLE_COLLECTION_CLASS(XPCWrappedNative)

// No need to unlink the JS objects: if the XPCWrappedNative is cycle
// collected then its mFlatJSObject will be cycle collected too and
// finalization of the mFlatJSObject will unlink the JS objects (see
// XPC_WN_NoHelper_Finalize and FlatJSObjectFinalized).
NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(XPCWrappedNative)
  tmp->ExpireWrapper();
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN_INTERNAL(XPCWrappedNative)
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_tmp_invalid(tmp->IsValid() ? 1 : 0) != 0) {
  #else
  if (!tmp->IsValid()) {
  #endif
    return NS_OK;
  }

  if (MOZ_UNLIKELY(cb.WantDebugInfo())) {
    char name[72];
    nsCOMPtr<nsIXPCScriptable> scr = tmp->GetScriptable();
    if (scr) {
      SprintfLiteral(name, "XPCWrappedNative (%s)", scr->GetJSClass()->name);
    } else {
      SprintfLiteral(name, "XPCWrappedNative");
    }

    cb.DescribeRefCountedNode(tmp->mRefCnt.get(), name);
  } else {
    NS_IMPL_CYCLE_COLLECTION_DESCRIBE(XPCWrappedNative, tmp->mRefCnt.get())
  }

  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_has_ext_ref(tmp->HasExternalReference() ? 1 : 0) != 0) {
  #else
  if (tmp->HasExternalReference()) {
  #endif
    // If our refcount is > 1, our reference to the flat JS object is
    // considered "strong", and we're going to traverse it.
    //
    // If our refcount is <= 1, our reference to the flat JS object is
    // considered "weak", and we're *not* going to traverse it.
    //
    // This reasoning is in line with the slightly confusing lifecycle rules
    // for XPCWrappedNatives, described in a larger comment below and also
    // on our wiki at http://wiki.mozilla.org/XPConnect_object_wrapping

    JSObject* obj = tmp->GetFlatJSObjectPreserveColor();
    NS_CYCLE_COLLECTION_NOTE_EDGE_NAME(cb, "mFlatJSObject");
    cb.NoteJSChild(JS::GCCellPtr(obj));
  }

  // XPCWrappedNative keeps its native object alive.
  NS_CYCLE_COLLECTION_NOTE_EDGE_NAME(cb, "mIdentity");
  cb.NoteXPCOMChild(tmp->GetIdentityObject());

  tmp->NoteTearoffs(cb);

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

void XPCWrappedNative::Suspect(nsCycleCollectionNoteRootCallback& cb) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn5_invalid_or_expired(IsValid() ? 1 : 0, (IsValid() && IsWrapperExpired()) ? 1 : 0) != 0) {
#else
  if (!IsValid() || IsWrapperExpired()) {
#endif
    return;
  }

  MOZ_ASSERT(NS_IsMainThread(),
             "Suspecting wrapped natives from non-main thread");

  // Only record objects that might be part of a cycle as roots, unless
  // the callback wants all traces (a debug feature). Do this even if
  // the XPCWN doesn't own the JS reflector object in case the reflector
  // keeps alive other C++ things. This is safe because if the reflector
  // had died the reference from the XPCWN to it would have been cleared.
  JSObject* obj = GetFlatJSObjectPreserveColor();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn5_gray_or_all_traces(JS::ObjectIsMarkedGray(obj) ? 1 : 0, (!JS::ObjectIsMarkedGray(obj) && cb.WantAllTraces()) ? 1 : 0) != 0) {
#else
  if (JS::ObjectIsMarkedGray(obj) || cb.WantAllTraces()) {
#endif
    cb.NoteJSRoot(obj);
  }
}

void XPCWrappedNative::NoteTearoffs(nsCycleCollectionTraversalCallback& cb) {
  // Tearoffs hold their native object alive. If their JS object hasn't been
  // finalized yet we'll note the edge between the JS object and the native
  // (see nsXPConnect::Traverse), but if their JS object has been finalized
  // then the tearoff is only reachable through the XPCWrappedNative, so we
  // record an edge here.
  for (XPCWrappedNativeTearOff* to = &mFirstTearOff; to;
       to = to->GetNextTearOff()) {
    JSObject* jso = to->GetJSObjectPreserveColor();
    #ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn5_no_jso(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(jso))) != 0) {
    #else
    if (!jso) {
    #endif
      NS_CYCLE_COLLECTION_NOTE_EDGE_NAME(cb, "tearoff's mNative");
      cb.NoteXPCOMChild(to->GetNative());
    }
  }
}

#ifdef XPC_CHECK_CLASSINFO_CLAIMS
static void DEBUG_CheckClassInfoClaims(XPCWrappedNative* wrapper);
#else
#  define DEBUG_CheckClassInfoClaims(wrapper) ((void)0)
#endif

/***************************************************************************/
static nsresult FinishCreate(JSContext* cx, XPCWrappedNativeScope* Scope,
                             XPCNativeInterface* Interface,
                             nsWrapperCache* cache, XPCWrappedNative* inWrapper,
                             XPCWrappedNative** resultWrapper);

// static
//
// This method handles the special case of wrapping a new global object.
//
// The normal code path for wrapping natives goes through
// XPCConvert::NativeInterface2JSObject, XPCWrappedNative::GetNewOrUsed,
// and finally into XPCWrappedNative::Init. Unfortunately, this path assumes
// very early on that we have an XPCWrappedNativeScope and corresponding global
// JS object, which are the very things we need to create here. So we special-
// case the logic and do some things in a different order.
nsresult XPCWrappedNative::WrapNewGlobal(JSContext* cx,
                                         xpcObjectHelper& nativeHelper,
                                         nsIPrincipal* principal,
                                         JS::RealmOptions& aOptions,
                                         XPCWrappedNative** wrappedGlobal) {
  nsCOMPtr<nsISupports> identity = do_QueryInterface(nativeHelper.Object());

  // The object should specify that it's meant to be global.
  MOZ_ASSERT(nativeHelper.GetScriptableFlags() &
             XPC_SCRIPTABLE_IS_GLOBAL_OBJECT);

  // We shouldn't be reusing globals.
  MOZ_ASSERT(!nativeHelper.GetWrapperCache() ||
             !nativeHelper.GetWrapperCache()->GetWrapperPreserveColor());

  // Get the nsIXPCScriptable. This will tell us the JSClass of the object
  // we're going to create.
  nsCOMPtr<nsIXPCScriptable> scrProto;
  nsCOMPtr<nsIXPCScriptable> scrWrapper;
  GatherScriptable(identity, nativeHelper.GetClassInfo(),
                   getter_AddRefs(scrProto), getter_AddRefs(scrWrapper));
  MOZ_ASSERT(scrWrapper);

  // Finally, we get to the JSClass.
  const JSClass* clasp = scrWrapper->GetJSClass();
#ifdef MOZ_FIREBLOOD_GECKO
  MOZ_ASSERT(fb_mod_xpcwn_is_global_flag(static_cast<uint32_t>(clasp->flags),
                                         static_cast<uint32_t>(JSCLASS_IS_GLOBAL)) !=
             0);
#else
  MOZ_ASSERT(clasp->flags & JSCLASS_IS_GLOBAL);
#endif

  // Create the global.
  aOptions.creationOptions().setTrace(XPCWrappedNative::Trace);
  xpc::SetPrefableRealmOptions(aOptions);

  RootedObject global(cx,
                      xpc::CreateGlobalObject(cx, clasp, principal, aOptions));
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_no_global(global ? 1 : 0) != 0) {
  #else
  if (!global) {
  #endif
    return NS_ERROR_FAILURE;
  }
  XPCWrappedNativeScope* scope = ObjectScope(global);

  // Immediately enter the global's realm, so that everything else we
  // create ends up there.
  JSAutoRealm ar(cx, global);

  // Make a proto.
  XPCWrappedNativeProto* proto = XPCWrappedNativeProto::GetNewOrUsed(
      cx, scope, nativeHelper.GetClassInfo(), scrProto);
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_no_proto(proto ? 1 : 0) != 0) {
  #else
  if (!proto) {
  #endif
    return NS_ERROR_FAILURE;
  }

  // Set up the prototype on the global.
  MOZ_ASSERT(proto->GetJSProtoObject());
  RootedObject protoObj(cx, proto->GetJSProtoObject());
  bool success = JS_SetPrototype(cx, global, protoObj);
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_fail_a(success ? 1 : 0) != 0) {
  #else
  if (!success) {
  #endif
    return NS_ERROR_FAILURE;
  }

  // Construct the wrapper, which takes over the strong reference to the
  // native object.
  RefPtr<XPCWrappedNative> wrapper =
      new XPCWrappedNative(std::move(identity), proto);

  //
  // We don't call ::Init() on this wrapper, because our setup requirements
  // are different for globals. We do our setup inline here, instead.
  //

  wrapper->mScriptable = scrWrapper;

  // Set the JS object to the global we already created.
  wrapper->SetFlatJSObject(global);

  // Set the reserved slot to the XPCWrappedNative.
  static_assert(JSCLASS_GLOBAL_APPLICATION_SLOTS > 0,
                "Need at least one slot for JSCLASS_SLOT0_IS_NSISUPPORTS");
  JS::SetObjectISupports(global, wrapper);

  // There are dire comments elsewhere in the code about how a GC can
  // happen somewhere after wrapper initialization but before the wrapper is
  // added to the hashtable in FinishCreate(). It's not clear if that can
  // happen here, but let's just be safe for now.
  AutoMarkingWrappedNativePtr wrapperMarker(cx, wrapper);

  // Call the common Init finish routine. This mainly just does an AddRef
  // on behalf of XPConnect (the corresponding Release is in the finalizer
  // hook), but it does some other miscellaneous things too, so we don't
  // inline it.
  success = wrapper->FinishInit(cx);
  MOZ_ASSERT(success);

  // Go through some extra work to find the tearoff. This is kind of silly
  // on a conceptual level: the point of tearoffs is to cache the results
  // of QI-ing mIdentity to different interfaces, and we don't need that
  // since we're dealing with nsISupports. But lots of code expects tearoffs
  // to exist for everything, so we just follow along.
  RefPtr<XPCNativeInterface> iface =
      XPCNativeInterface::GetNewOrUsed(cx, &NS_GET_IID(nsISupports));
  MOZ_ASSERT(iface);
  nsresult status;
  success = wrapper->FindTearOff(cx, iface, false, &status);
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_fail_b(success ? 1 : 0) != 0) {
  #else
  if (!success) {
  #endif
    return status;
  }

  // Call the common creation finish routine. This does all of the bookkeeping
  // like inserting the wrapper into the wrapper map and setting up the wrapper
  // cache.
  nsresult rv = FinishCreate(cx, scope, iface, nativeHelper.GetWrapperCache(),
                             wrapper, wrappedGlobal);
  NS_ENSURE_SUCCESS(rv, rv);

  return NS_OK;
}

// static
nsresult XPCWrappedNative::GetNewOrUsed(JSContext* cx, xpcObjectHelper& helper,
                                        XPCWrappedNativeScope* Scope,
                                        XPCNativeInterface* Interface,
                                        XPCWrappedNative** resultWrapper) {
  MOZ_ASSERT(Interface);
  nsWrapperCache* cache = helper.GetWrapperCache();

  MOZ_ASSERT(!cache || !cache->GetWrapperPreserveColor(),
             "We assume the caller already checked if it could get the "
             "wrapper from the cache.");

  nsresult rv;

  MOZ_ASSERT(!Scope->GetRuntime()->GCIsRunning(),
             "XPCWrappedNative::GetNewOrUsed called during GC");

  nsCOMPtr<nsISupports> identity = do_QueryInterface(helper.Object());

  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_no_identity(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(identity.get()))) != 0) {
  #else
  if (!identity) {
  #endif
    NS_ERROR("This XPCOM object fails in QueryInterface to nsISupports!");
    return NS_ERROR_FAILURE;
  }

  RefPtr<XPCWrappedNative> wrapper;

  Native2WrappedNativeMap* map = Scope->GetWrappedNativeMap();
  // Some things are nsWrapperCache subclasses but never use the cache, so go
  // ahead and check our map even if we have a cache and it has no existing
  // wrapper: we might have an XPCWrappedNative anyway.
  wrapper = map->Find(identity);

  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_has_wrapper(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wrapper))) != 0) {
  #else
  if (wrapper) {
  #endif
    if (!wrapper->FindTearOff(cx, Interface, false, &rv)) {
      MOZ_ASSERT(NS_FAILED(rv), "returning NS_OK on failure");
      return rv;
    }
    wrapper.forget(resultWrapper);
    return NS_OK;
  }

  // There is a chance that the object wants to have the self-same JSObject
  // reflection regardless of the scope into which we are reflecting it.
  // Many DOM objects require this. The scriptable helper specifies this
  // in preCreate by indicating a 'parent' of a particular scope.
  //
  // To handle this we need to get the scriptable helper early and ask it.
  // It is possible that we will then end up forwarding this entire call
  // to this same function but with a different scope.

  // If we are making a wrapper for an nsIClassInfo singleton then
  // We *don't* want to have it use the prototype meant for instances
  // of that class.
  uint32_t classInfoFlags;
  bool isClassInfoSingleton =
      helper.GetClassInfo() == helper.Object() &&
      NS_SUCCEEDED(helper.GetClassInfo()->GetFlags(&classInfoFlags)) &&
      (classInfoFlags & nsIClassInfo::SINGLETON_CLASSINFO);

  nsIClassInfo* info = helper.GetClassInfo();

  nsCOMPtr<nsIXPCScriptable> scrProto;
  nsCOMPtr<nsIXPCScriptable> scrWrapper;

  // Gather scriptable create info if we are wrapping something
  // other than an nsIClassInfo object. We need to not do this for
  // nsIClassInfo objects because often nsIClassInfo implementations
  // are also nsIXPCScriptable helper implementations, but the helper
  // code is obviously intended for the implementation of the class
  // described by the nsIClassInfo, not for the class info object
  // itself.
  #ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn5_not_ci_singleton(isClassInfoSingleton ? 1 : 0) != 0) {
  #else
  if (!isClassInfoSingleton) {
  #endif
    GatherScriptable(identity, info, getter_AddRefs(scrProto),
                     getter_AddRefs(scrWrapper));
  }

  RootedObject parent(cx, Scope->GetGlobalForWrappedNatives());

  mozilla::Maybe<JSAutoRealm> ar;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn6_want_precreate(scrWrapper ? 1 : 0, (scrWrapper && scrWrapper->WantPreCreate()) ? 1 : 0) != 0) {
#else
  if (scrWrapper && scrWrapper->WantPreCreate()) {
#endif
    RootedObject plannedParent(cx, parent);
    nsresult rv = scrWrapper->PreCreate(identity, cx, parent, parent.address());
    if (NS_FAILED(rv)) {
      return rv;
    }
    rv = NS_OK;

    MOZ_ASSERT(!xpc::WrapperFactory::IsXrayWrapper(parent),
               "Xray wrapper being used to parent XPCWrappedNative?");

    MOZ_ASSERT(JS_IsGlobalObject(parent),
               "Non-global being used to parent XPCWrappedNative?");

    ar.emplace(static_cast<JSContext*>(cx), parent);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn2_parent_changed(parent == plannedParent ? 1 : 0) != 0) {
#else
    if (parent != plannedParent) {
#endif
      XPCWrappedNativeScope* betterScope = ObjectScope(parent);
      MOZ_ASSERT(betterScope != Scope,
                 "How can we have the same scope for two different globals?");
      return GetNewOrUsed(cx, helper, betterScope, Interface, resultWrapper);
    }

    // Take the performance hit of checking the hashtable again in case
    // the preCreate call caused the wrapper to get created through some
    // interesting path (the DOM code tends to make this happen sometimes).

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn6_has_cache(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cache))) != 0) {
#else
    if (cache) {
#endif
      RootedObject cached(cx, cache->GetWrapper());
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn6_has_cached(cached ? 1 : 0) != 0) {
#else
      if (cached) {
#endif
        wrapper = XPCWrappedNative::Get(cached);
      }
    } else {
      wrapper = map->Find(identity);
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn6_has_wrapper(wrapper ? 1 : 0) != 0) {
#else
    if (wrapper) {
#endif
      if (!wrapper->FindTearOff(cx, Interface, false, &rv)) {
        MOZ_ASSERT(NS_FAILED(rv), "returning NS_OK on failure");
        return rv;
      }
      wrapper.forget(resultWrapper);
      return NS_OK;
    }
  } else {
    ar.emplace(static_cast<JSContext*>(cx), parent);
  }

  AutoMarkingWrappedNativeProtoPtr proto(cx);

  // If there is ClassInfo (and we are not building a wrapper for the
  // nsIClassInfo interface) then we use a wrapper that needs a prototype.

  // Note that the security check happens inside FindTearOff - after the
  // wrapper is actually created, but before JS code can see it.

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn3_use_proto(info ? 1 : 0, isClassInfoSingleton ? 1 : 0) != 0) {
    proto = XPCWrappedNativeProto::GetNewOrUsed(cx, Scope, info, scrProto);
    if (fb_mod_xpcwn3_no_proto(proto ? 1 : 0) != 0) {
#else
  if (info && !isClassInfoSingleton) {
    proto = XPCWrappedNativeProto::GetNewOrUsed(cx, Scope, info, scrProto);
    if (!proto) {
#endif
      return NS_ERROR_FAILURE;
    }

    wrapper = new XPCWrappedNative(std::move(identity), proto);
  } else {
    RefPtr<XPCNativeInterface> iface = Interface;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn6_no_iface(iface ? 1 : 0) != 0) {
#else
    if (!iface) {
#endif
      iface = XPCNativeInterface::GetISupports(cx);
    }

    XPCNativeSetKey key(cx, iface);
    RefPtr<XPCNativeSet> set = XPCNativeSet::GetNewOrUsed(cx, &key);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn6_no_set(set ? 1 : 0) != 0) {
#else
    if (!set) {
#endif
      return NS_ERROR_FAILURE;
    }

    wrapper = new XPCWrappedNative(std::move(identity), Scope, set.forget());
  }

  MOZ_ASSERT(!xpc::WrapperFactory::IsXrayWrapper(parent),
             "Xray wrapper being used to parent XPCWrappedNative?");

  // We use an AutoMarkingPtr here because it is possible for JS gc to happen
  // after we have Init'd the wrapper but *before* we add it to the hashtable.
  // This would cause the mSet to get collected and we'd later crash. I've
  // *seen* this happen.
  AutoMarkingWrappedNativePtr wrapperMarker(cx, wrapper);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn6_init_fail(wrapper->Init(cx, scrWrapper) ? 1 : 0) != 0) {
#else
  if (!wrapper->Init(cx, scrWrapper)) {
#endif
    return NS_ERROR_FAILURE;
  }

  if (!wrapper->FindTearOff(cx, Interface, false, &rv)) {
    MOZ_ASSERT(NS_FAILED(rv), "returning NS_OK on failure");
    return rv;
  }

  return FinishCreate(cx, Scope, Interface, cache, wrapper, resultWrapper);
}

static nsresult FinishCreate(JSContext* cx, XPCWrappedNativeScope* Scope,
                             XPCNativeInterface* Interface,
                             nsWrapperCache* cache, XPCWrappedNative* inWrapper,
                             XPCWrappedNative** resultWrapper) {
  MOZ_ASSERT(inWrapper);

  Native2WrappedNativeMap* map = Scope->GetWrappedNativeMap();

  RefPtr<XPCWrappedNative> wrapper;
  // Deal with the case where the wrapper got created as a side effect
  // of one of our calls out of this code. Add() returns the (possibly
  // pre-existing) wrapper that ultimately ends up in the map, which is
  // what we want.
  wrapper = map->Add(inWrapper);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn3_no_wrapper(wrapper ? 1 : 0) != 0) {
    return NS_ERROR_FAILURE;
  }

  if (fb_mod_xpcwn3_same_wrapper(
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wrapper)),
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inWrapper))) != 0) {
#else
  if (!wrapper) {
    return NS_ERROR_FAILURE;
  }

  if (wrapper == inWrapper) {
#endif
    JSObject* flat = wrapper->GetFlatJSObject();
    MOZ_ASSERT(!cache || !cache->GetWrapperPreserveColor() ||
                   flat == cache->GetWrapperPreserveColor(),
               "This object has a cached wrapper that's different from "
               "the JSObject held by its native wrapper?");

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn5_cache_no_wrapper(cache ? 1 : 0, (cache && cache->GetWrapperPreserveColor()) ? 1 : 0) != 0) {
#else
    if (cache && !cache->GetWrapperPreserveColor()) {
#endif
      cache->SetWrapper(flat);
    }
  }

  DEBUG_CheckClassInfoClaims(wrapper);
  wrapper.forget(resultWrapper);
  return NS_OK;
}

// This ctor is used if this object will have a proto.
XPCWrappedNative::XPCWrappedNative(nsCOMPtr<nsISupports>&& aIdentity,
                                   XPCWrappedNativeProto* aProto)
    : mMaybeProto(aProto), mSet(aProto->GetSet()) {
  MOZ_ASSERT(NS_IsMainThread());

  mIdentity = aIdentity;
  mFlatJSObject.setFlags(FLAT_JS_OBJECT_VALID);

  MOZ_ASSERT(mMaybeProto, "bad ctor param");
  MOZ_ASSERT(mSet, "bad ctor param");
}

// This ctor is used if this object will NOT have a proto.
XPCWrappedNative::XPCWrappedNative(nsCOMPtr<nsISupports>&& aIdentity,
                                   XPCWrappedNativeScope* aScope,
                                   RefPtr<XPCNativeSet>&& aSet)
    : mMaybeScope(TagScope(aScope)), mSet(std::move(aSet)) {
  MOZ_ASSERT(NS_IsMainThread());

  mIdentity = aIdentity;
  mFlatJSObject.setFlags(FLAT_JS_OBJECT_VALID);

  MOZ_ASSERT(aScope, "bad ctor param");
  MOZ_ASSERT(mSet, "bad ctor param");
}

XPCWrappedNative::~XPCWrappedNative() { Destroy(); }

void XPCWrappedNative::Destroy() {
  mScriptable = nullptr;

#ifdef DEBUG
  // Check that this object has already been swept from the map.
  XPCWrappedNativeScope* scope = GetScope();
  if (scope) {
    Native2WrappedNativeMap* map = scope->GetWrappedNativeMap();
    MOZ_ASSERT(map->Find(GetIdentityObject()) != this);
  }
#endif

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn6_has_identity(mIdentity ? 1 : 0) != 0) {
#else
  if (mIdentity) {
#endif
    XPCJSRuntime* rt = GetRuntime();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn5_rt_finalizing(rt ? 1 : 0, (rt && rt->GetDoingFinalization()) ? 1 : 0) != 0) {
#else
    if (rt && rt->GetDoingFinalization()) {
#endif
      DeferredFinalize(mIdentity.forget().take());
    } else {
      mIdentity = nullptr;
    }
  }

  mMaybeScope = nullptr;
}

// A hack for bug 517665, increase the probability for GC.
// TODO: Try removing this and just using the actual size of the object.
static const size_t GCMemoryFactor = 2;

inline void XPCWrappedNative::SetFlatJSObject(JSObject* object) {
  MOZ_ASSERT(!mFlatJSObject);
  MOZ_ASSERT(object);

  JS::AddAssociatedMemory(object, sizeof(*this) * GCMemoryFactor,
                          JS::MemoryUse::XPCWrappedNative);

  mFlatJSObject = object;
  mFlatJSObject.setFlags(FLAT_JS_OBJECT_VALID);
}

inline void XPCWrappedNative::UnsetFlatJSObject() {
  MOZ_ASSERT(mFlatJSObject);

  JS::RemoveAssociatedMemory(mFlatJSObject.unbarrieredGetPtr(),
                             sizeof(*this) * GCMemoryFactor,
                             JS::MemoryUse::XPCWrappedNative);

  mFlatJSObject = nullptr;
  mFlatJSObject.unsetFlags(FLAT_JS_OBJECT_VALID);
}

// This is factored out so that it can be called publicly.
// static
nsIXPCScriptable* XPCWrappedNative::GatherProtoScriptable(
    nsIClassInfo* classInfo) {
  MOZ_ASSERT(classInfo, "bad param");

  nsCOMPtr<nsIXPCScriptable> helper;
  nsresult rv = classInfo->GetScriptableHelper(getter_AddRefs(helper));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn3_ok_and_helper(NS_SUCCEEDED(rv) ? 1 : 0,
                                  helper ? 1 : 0) != 0) {
#else
  if (NS_SUCCEEDED(rv) && helper) {
#endif
    return helper;
  }

  return nullptr;
}

// static
void XPCWrappedNative::GatherScriptable(nsISupports* aObj,
                                        nsIClassInfo* aClassInfo,
                                        nsIXPCScriptable** aScrProto,
                                        nsIXPCScriptable** aScrWrapper) {
  MOZ_ASSERT(!*aScrProto, "bad param");
  MOZ_ASSERT(!*aScrWrapper, "bad param");

  nsCOMPtr<nsIXPCScriptable> scrProto;
  nsCOMPtr<nsIXPCScriptable> scrWrapper;

  // Get the class scriptable helper (if present)
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn6_has_class_info(aClassInfo ? 1 : 0) != 0) {
#else
  if (aClassInfo) {
#endif
    scrProto = GatherProtoScriptable(aClassInfo);
  }

  // Do the same for the wrapper specific scriptable
  scrWrapper = do_QueryInterface(aObj);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn6_has_scr_wrapper(scrWrapper ? 1 : 0) != 0) {
#else
  if (scrWrapper) {
#endif
    // A whole series of assertions to catch bad uses of scriptable flags on
    // the scrWrapper...

    // Can't set WANT_PRECREATE on an instance scriptable without also
    // setting it on the class scriptable.
    MOZ_ASSERT_IF(scrWrapper->WantPreCreate(),
                  scrProto && scrProto->WantPreCreate());

    // Can't set DONT_ENUM_QUERY_INTERFACE on an instance scriptable
    // without also setting it on the class scriptable (if present).
    MOZ_ASSERT_IF(scrWrapper->DontEnumQueryInterface() && scrProto,
                  scrProto->DontEnumQueryInterface());

    // Can't set ALLOW_PROP_MODS_DURING_RESOLVE on an instance scriptable
    // without also setting it on the class scriptable (if present).
    MOZ_ASSERT_IF(scrWrapper->AllowPropModsDuringResolve() && scrProto,
                  scrProto->AllowPropModsDuringResolve());
  } else {
    scrWrapper = scrProto;
  }

  scrProto.forget(aScrProto);
  scrWrapper.forget(aScrWrapper);
}

bool XPCWrappedNative::Init(JSContext* cx, nsIXPCScriptable* aScriptable) {
  // Setup our scriptable...
  MOZ_ASSERT(!mScriptable);
  mScriptable = aScriptable;

  // create our flatJSObject

  const JSClass* jsclazz =
      mScriptable ? mScriptable->GetJSClass() : &XPC_WN_NoHelper_JSClass;

  // We should have the global jsclass flag if and only if we're a global.
  MOZ_ASSERT_IF(mScriptable, !!mScriptable->IsGlobalObject() ==
                                 !!(jsclazz->flags & JSCLASS_IS_GLOBAL));

  MOZ_ASSERT(jsclazz && jsclazz->name && jsclazz->flags &&
                 jsclazz->getResolve() && jsclazz->hasFinalize(),
             "bad class");

  RootedObject protoJSObject(cx, HasProto() ? GetProto()->GetJSProtoObject()
                                            : JS::GetRealmObjectPrototype(cx));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn6_no_proto_obj(protoJSObject ? 1 : 0) != 0) {
#else
  if (!protoJSObject) {
#endif
    return false;
  }

  JSObject* object = JS_NewObjectWithGivenProto(cx, jsclazz, protoJSObject);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_no_object(object ? 1 : 0) != 0) {
#else
  if (!object) {
#endif
    return false;
  }

  SetFlatJSObject(object);

  JS::SetObjectISupports(mFlatJSObject, this);

  return FinishInit(cx);
}

bool XPCWrappedNative::FinishInit(JSContext* cx) {
  // This reference will be released when mFlatJSObject is finalized.
  // Since this reference will push the refcount to 2 it will also root
  // mFlatJSObject;
  MOZ_ASSERT(1 == mRefCnt, "unexpected refcount value");
  NS_ADDREF(this);

  return true;
}

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(XPCWrappedNative)
  NS_INTERFACE_MAP_ENTRY(nsIXPConnectWrappedNative)
  NS_INTERFACE_MAP_ENTRY(nsIXPConnectJSObjectHolder)
  NS_INTERFACE_MAP_ENTRY_AMBIGUOUS(nsISupports, nsIXPConnectWrappedNative)
NS_INTERFACE_MAP_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(XPCWrappedNative)

// Release calls Destroy() immediately when the refcount drops to 0 to
// clear the weak references nsXPConnect has to XPCWNs and to ensure there
// are no pointers to dying protos.
NS_IMPL_CYCLE_COLLECTING_RELEASE_WITH_LAST_RELEASE(XPCWrappedNative, Destroy())

/*
 *  Wrapped Native lifetime management is messy!
 *
 *  - At creation we push the refcount to 2 (only one of which is owned by
 *    the native caller that caused the wrapper creation).
 *  - During the JS GC Mark phase we mark any wrapper with a refcount > 1.
 *  - The *only* thing that can make the wrapper get destroyed is the
 *    finalization of mFlatJSObject. And *that* should only happen if the only
 *    reference is the single extra (internal) reference we hold.
 *
 *  - The wrapper has a pointer to the nsISupports 'view' of the wrapped native
 *    object i.e... mIdentity. This is held until the wrapper's refcount goes
 *    to zero and the wrapper is released, or until an expired wrapper (i.e.,
 *    one unlinked by the cycle collector) has had its JS object finalized.
 *
 *  - The wrapper also has 'tearoffs'. It has one tearoff for each interface
 *    that is actually used on the native object. 'Used' means we have either
 *    needed to QueryInterface to verify the availability of that interface
 *    of that we've had to QueryInterface in order to actually make a call
 *    into the wrapped object via the pointer for the given interface.
 *
 *  - Each tearoff's 'mNative' member (if non-null) indicates one reference
 *    held by our wrapper on the wrapped native for the given interface
 *    associated with the tearoff. If we release that reference then we set
 *    the tearoff's 'mNative' to null.
 *
 *  - We use the occasion of the JavaScript GCCallback for the JSGC_MARK_END
 *    event to scan the tearoffs of all wrappers for non-null mNative members
 *    that represent unused references. We can tell that a given tearoff's
 *    mNative is unused by noting that no live XPCCallContexts hold a pointer
 *    to the tearoff.
 *
 *  - As a time/space tradeoff we may decide to not do this scanning on
 *    *every* JavaScript GC. We *do* want to do this *sometimes* because
 *    we want to allow for wrapped native's to do their own tearoff patterns.
 *    So, we want to avoid holding references to interfaces that we don't need.
 *    At the same time, we don't want to be bracketing every call into a
 *    wrapped native object with a QueryInterface/Release pair. And we *never*
 *    make a call into the object except via the correct interface for which
 *    we've QI'd.
 *
 *  - Each tearoff *can* have a mJSObject whose lazily resolved properties
 *    represent the methods/attributes/constants of that specific interface.
 *    This is optionally reflected into JavaScript as "foo.nsIFoo" when "foo"
 *    is the name of mFlatJSObject and "nsIFoo" is the name of the given
 *    interface associated with the tearoff. When we create the tearoff's
 *    mJSObject we set it's parent to be mFlatJSObject. This way we know that
 *    when mFlatJSObject get's collected there are no outstanding reachable
 *    tearoff mJSObjects. Note that we must clear the private of any lingering
 *    mJSObjects at this point because we have no guarentee of the *order* of
 *    finalization within a given gc cycle.
 */

void XPCWrappedNative::FlatJSObjectFinalized() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_invalid_a(IsValid() ? 1 : 0) != 0) {
#else
  if (!IsValid()) {
#endif
    return;
  }

  // Iterate the tearoffs and null out each of their JSObject's privates.
  // This will keep them from trying to access their pointers to the
  // dying tearoff object. We can safely assume that those remaining
  // JSObjects are about to be finalized too.

  for (XPCWrappedNativeTearOff* to = &mFirstTearOff; to;
       to = to->GetNextTearOff()) {
    JSObject* jso = to->GetJSObjectPreserveColor();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn7_has_jso(jso ? 1 : 0) != 0) {
#else
    if (jso) {
#endif
      JS::SetReservedSlot(jso, XPCWrappedNativeTearOff::TearOffSlot,
                          JS::UndefinedValue());
      to->JSObjectFinalized();
    }

    // We also need to release any native pointers held...
    RefPtr<nsISupports> native = to->TakeNative();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn3_can_defer_fin(native ? 1 : 0, GetRuntime() ? 1 : 0) != 0) {
#else
    if (native && GetRuntime()) {
#endif
      DeferredFinalize(native.forget().take());
    }

    to->SetInterface(nullptr);
  }

  nsWrapperCache* cache = nullptr;
  CallQueryInterface(mIdentity, &cache);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_has_cache_a(cache ? 1 : 0) != 0) {
#else
  if (cache) {
#endif
    cache->ClearWrapper(mFlatJSObject.unbarrieredGetPtr());
  }

  UnsetFlatJSObject();

  MOZ_ASSERT(mIdentity, "bad pointer!");

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_expired(IsWrapperExpired() ? 1 : 0) != 0) {
#else
  if (IsWrapperExpired()) {
#endif
    Destroy();
  }

  // Note that it's not safe to touch mNativeWrapper here since it's
  // likely that it has already been finalized.

  Release();
}

void XPCWrappedNative::FlatJSObjectMoved(JSObject* obj, const JSObject* old) {
  JS::AutoAssertGCCallback inCallback;
  MOZ_ASSERT(mFlatJSObject == old);

  nsWrapperCache* cache = nullptr;
  CallQueryInterface(mIdentity, &cache);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_has_cache_b(cache ? 1 : 0) != 0) {
#else
  if (cache) {
#endif
    cache->UpdateWrapper(obj, old);
  }

  mFlatJSObject = obj;
}

void XPCWrappedNative::SystemIsBeingShutDown() {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_invalid_b(IsValid() ? 1 : 0) != 0) {
#else
  if (!IsValid()) {
#endif
    return;
  }

  // The long standing strategy is to leak some objects still held at shutdown.
  // The general problem is that propagating release out of xpconnect at
  // shutdown time causes a world of problems.

  // We leak mIdentity (see above).

  // Short circuit future finalization.
  JS::SetObjectISupports(mFlatJSObject, nullptr);
  UnsetFlatJSObject();

  XPCWrappedNativeProto* proto = GetProto();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_has_proto(HasProto() ? 1 : 0) != 0) {
#else
  if (HasProto()) {
#endif
    proto->SystemIsBeingShutDown();
  }

  // We don't clear mScriptable here. The destructor will do it.

  // Cleanup the tearoffs.
  for (XPCWrappedNativeTearOff* to = &mFirstTearOff; to;
       to = to->GetNextTearOff()) {
    if (JSObject* jso = to->GetJSObjectPreserveColor()) {
      JS::SetReservedSlot(jso, XPCWrappedNativeTearOff::TearOffSlot,
                          JS::UndefinedValue());
      to->SetJSObject(nullptr);
    }
    // We leak the tearoff mNative
    // (for the same reason we leak mIdentity - see above).
    (void)to->TakeNative().take();
    to->SetInterface(nullptr);
  }
}

/***************************************************************************/

bool XPCWrappedNative::ExtendSet(JSContext* aCx,
                                 XPCNativeInterface* aInterface) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn7_missing_iface(mSet->HasInterface(aInterface) ? 1 : 0) != 0) {
#else
  if (!mSet->HasInterface(aInterface)) {
#endif
    XPCNativeSetKey key(mSet, aInterface);
    RefPtr<XPCNativeSet> newSet = XPCNativeSet::GetNewOrUsed(aCx, &key);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn7_no_new_set(newSet ? 1 : 0) != 0) {
#else
    if (!newSet) {
#endif
      return false;
    }

    mSet = std::move(newSet);
  }
  return true;
}

XPCWrappedNativeTearOff* XPCWrappedNative::FindTearOff(
    JSContext* cx, XPCNativeInterface* aInterface,
    bool needJSObject /* = false */, nsresult* pError /* = nullptr */) {
  nsresult rv = NS_OK;
  XPCWrappedNativeTearOff* to;
  XPCWrappedNativeTearOff* firstAvailable = nullptr;

  XPCWrappedNativeTearOff* lastTearOff;
  for (lastTearOff = to = &mFirstTearOff; to;
       lastTearOff = to, to = to->GetNextTearOff()) {
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn4_iface_ptr_eq(
            reinterpret_cast<uintptr_t>(to->GetInterface()),
            reinterpret_cast<uintptr_t>(aInterface)) != 0) {
#else
    if (to->GetInterface() == aInterface) {
#endif
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_xpcwn5_need_tearoff_obj(needJSObject ? 1 : 0, (needJSObject && to->GetJSObjectPreserveColor()) ? 1 : 0) != 0) {
#else
      if (needJSObject && !to->GetJSObjectPreserveColor()) {
#endif
        AutoMarkingWrappedNativeTearOffPtr tearoff(cx, to);
        bool ok = InitTearOffJSObject(cx, to);
        // During shutdown, we don't sweep tearoffs.  So make sure
        // to unmark manually in case the auto-marker marked us.
        // We shouldn't ever be getting here _during_ our
        // Mark/Sweep cycle, so this should be safe.
        to->Unmark();
#ifdef MOZ_FIREBLOOD_GECKO
        if (fb_mod_wn8_not_ok_a(ok ? 1 : 0) != 0) {
#else
        if (!ok) {
#endif
          to = nullptr;
          rv = NS_ERROR_OUT_OF_MEMORY;
        }
      }
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn8_has_perr_a(pError ? 1 : 0) != 0) {
#else
      if (pError) {
#endif
        *pError = rv;
      }
      return to;
    }
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn5_take_first_avail(firstAvailable ? 1 : 0, (!firstAvailable && to->IsAvailable()) ? 1 : 0) != 0) {
#else
    if (!firstAvailable && to->IsAvailable()) {
#endif
      firstAvailable = to;
    }
  }

  to = firstAvailable;

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_no_to(to ? 1 : 0) != 0) {
#else
  if (!to) {
#endif
    to = lastTearOff->AddTearOff();
  }

  {
    // Scope keeps |tearoff| from leaking across the rest of the function.
    AutoMarkingWrappedNativeTearOffPtr tearoff(cx, to);
    rv = InitTearOff(cx, to, aInterface, needJSObject);
    // During shutdown, we don't sweep tearoffs.  So make sure to unmark
    // manually in case the auto-marker marked us.  We shouldn't ever be
    // getting here _during_ our Mark/Sweep cycle, so this should be safe.
    to->Unmark();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn8_rv_fail_a(NS_FAILED(rv) ? 1 : 0) != 0) {
#else
    if (NS_FAILED(rv)) {
#endif
      to = nullptr;
    }
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_has_perr_b(pError ? 1 : 0) != 0) {
#else
  if (pError) {
#endif
    *pError = rv;
  }
  return to;
}

XPCWrappedNativeTearOff* XPCWrappedNative::FindTearOff(JSContext* cx,
                                                       const nsIID& iid) {
  RefPtr<XPCNativeInterface> iface = XPCNativeInterface::GetNewOrUsed(cx, &iid);
  return iface ? FindTearOff(cx, iface) : nullptr;
}

nsresult XPCWrappedNative::InitTearOff(JSContext* cx,
                                       XPCWrappedNativeTearOff* aTearOff,
                                       XPCNativeInterface* aInterface,
                                       bool needJSObject) {
  // Determine if the object really does this interface...

  const nsIID* iid = aInterface->GetIID();
  nsISupports* identity = GetIdentityObject();

  // This is an nsRefPtr instead of an nsCOMPtr because it may not be the
  // canonical nsISupports for this object.
  RefPtr<nsISupports> qiResult;

  // We are about to call out to other code.
  // So protect our intended tearoff.

  aTearOff->SetReserved();

  if (NS_FAILED(identity->QueryInterface(*iid, getter_AddRefs(qiResult))) ||
      !qiResult) {
    aTearOff->SetInterface(nullptr);
    return NS_ERROR_NO_INTERFACE;
  }

  // Guard against trying to build a tearoff for a shared nsIClassInfo.
  if (iid->Equals(NS_GET_IID(nsIClassInfo))) {
    nsCOMPtr<nsISupports> alternate_identity(do_QueryInterface(qiResult));
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn3_alt_ne_id(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(alternate_identity.get())),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(identity))) != 0) {
#else
    if (alternate_identity.get() != identity) {
#endif
      aTearOff->SetInterface(nullptr);
      return NS_ERROR_NO_INTERFACE;
    }
  }

  // Guard against trying to build a tearoff for an interface that is
  // aggregated and is implemented as a nsIXPConnectWrappedJS using this
  // self-same JSObject. The XBL system does this. If we mutate the set
  // of this wrapper then we will shadow the method that XBL has added to
  // the JSObject that it has inserted in the JS proto chain between our
  // JSObject and our XPCWrappedNativeProto's JSObject. If we let this
  // set mutation happen then the interface's methods will be added to
  // our JSObject, but calls on those methods will get routed up to
  // native code and into the wrappedJS - which will do a method lookup
  // on *our* JSObject and find the same method and make another call
  // into an infinite loop.
  // see: http://bugzilla.mozilla.org/show_bug.cgi?id=96725

  nsCOMPtr<nsIXPConnectWrappedJS> wrappedJS(do_QueryInterface(qiResult));
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_has_wrapped_js(wrappedJS ? 1 : 0) != 0) {
#else
  if (wrappedJS) {
#endif
    RootedObject jso(cx, wrappedJS->GetJSObject());
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn3_same_jso(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(jso.get())),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mFlatJSObject.get()))) != 0) {
#else
    if (jso == mFlatJSObject) {
#endif
      // The implementing JSObject is the same as ours! Just say OK
      // without actually extending the set.
      //
      // XXX It is a little cheesy to have FindTearOff return an
      // 'empty' tearoff. But this is the centralized place to do the
      // QI activities on the underlying object. *And* most caller to
      // FindTearOff only look for a non-null result and ignore the
      // actual tearoff returned. The only callers that do use the
      // returned tearoff make sure to check for either a non-null
      // JSObject or a matching Interface before proceeding.
      // I think we can get away with this bit of ugliness.

      aTearOff->SetInterface(nullptr);
      return NS_OK;
    }
  }

  if (NS_FAILED(nsXPConnect::SecurityManager()->CanCreateWrapper(
          cx, *iid, identity, GetClassInfo()))) {
    // the security manager vetoed. It should have set an exception.
    aTearOff->SetInterface(nullptr);
    return NS_ERROR_XPC_SECURITY_MANAGER_VETO;
  }

  // If this is not already in our set we need to extend our set.
  // Note: we do not cache the result of the previous call to HasInterface()
  // because we unlocked and called out in the interim and the result of the
  // previous call might not be correct anymore.

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn6_extend_failed(mSet->HasInterface(aInterface) ? 1 : 0, (!mSet->HasInterface(aInterface) && ExtendSet(cx, aInterface)) ? 1 : 0) != 0) {
#else
  if (!mSet->HasInterface(aInterface) && !ExtendSet(cx, aInterface)) {
#endif
    aTearOff->SetInterface(nullptr);
    return NS_ERROR_NO_INTERFACE;
  }

  aTearOff->SetInterface(aInterface);
  aTearOff->SetNative(qiResult);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn6_tearoff_init_fail(needJSObject ? 1 : 0, (needJSObject && InitTearOffJSObject(cx, aTearOff)) ? 1 : 0) != 0) {
#else
  if (needJSObject && !InitTearOffJSObject(cx, aTearOff)) {
#endif
    return NS_ERROR_OUT_OF_MEMORY;
  }

  return NS_OK;
}

bool XPCWrappedNative::InitTearOffJSObject(JSContext* cx,
                                           XPCWrappedNativeTearOff* to) {
  JSObject* obj = JS_NewObject(cx, &XPC_WN_Tearoff_JSClass);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_no_obj(obj ? 1 : 0) != 0) {
#else
  if (!obj) {
#endif
    return false;
  }

  JS::SetReservedSlot(obj, XPCWrappedNativeTearOff::TearOffSlot,
                      JS::PrivateValue(to));
  to->SetJSObject(obj);

  JS::SetReservedSlot(obj, XPCWrappedNativeTearOff::FlatObjectSlot,
                      JS::ObjectValue(*mFlatJSObject));
  return true;
}

/***************************************************************************/

static bool Throw(nsresult errNum, XPCCallContext& ccx) {
  XPCThrower::Throw(errNum, ccx);
  return false;
}

/***************************************************************************/

class MOZ_STACK_CLASS CallMethodHelper final {
  XPCCallContext& mCallContext;
  nsresult mInvokeResult;
  const nsXPTInterfaceInfo* const mIFaceInfo;
  const nsXPTMethodInfo* mMethodInfo;
  nsISupports* const mCallee;
  const uint16_t mVTableIndex;
  HandleId mIdxValueId;

  AutoTArray<nsXPTCVariant, 8> mDispatchParams;
  uint8_t mJSContextIndex;  // TODO make const
  uint8_t mOptArgcIndex;    // TODO make const

  Value* const mArgv;
  const uint32_t mArgc;

  MOZ_ALWAYS_INLINE bool GetArraySizeFromParam(const nsXPTType& type,
                                               HandleValue maybeArray,
                                               uint32_t* result);

  MOZ_ALWAYS_INLINE bool GetInterfaceTypeFromParam(const nsXPTType& type,
                                                   nsID* result) const;

  MOZ_ALWAYS_INLINE bool GetOutParamSource(uint8_t paramIndex,
                                           MutableHandleValue srcp) const;

  MOZ_ALWAYS_INLINE bool GatherAndConvertResults();

  MOZ_ALWAYS_INLINE bool QueryInterfaceFastPath();

  nsXPTCVariant* GetDispatchParam(uint8_t paramIndex) {
#ifdef MOZ_FIREBLOOD_GECKO
    paramIndex = static_cast<uint8_t>(fb_mod_wn2_adjust_dispatch_idx(
        static_cast<uint32_t>(paramIndex),
        static_cast<uint32_t>(mJSContextIndex),
        static_cast<uint32_t>(mOptArgcIndex)));
#else
    if (paramIndex >= mJSContextIndex) {
      paramIndex += 1;
    }
    if (paramIndex >= mOptArgcIndex) {
      paramIndex += 1;
    }
#endif
    return &mDispatchParams[paramIndex];
  }
  const nsXPTCVariant* GetDispatchParam(uint8_t paramIndex) const {
    return const_cast<CallMethodHelper*>(this)->GetDispatchParam(paramIndex);
  }

  MOZ_ALWAYS_INLINE bool InitializeDispatchParams();

  MOZ_ALWAYS_INLINE bool ConvertIndependentParams(bool* foundDependentParam);
  MOZ_ALWAYS_INLINE bool ConvertIndependentParam(uint8_t i);
  MOZ_ALWAYS_INLINE bool ConvertDependentParams();
  MOZ_ALWAYS_INLINE bool ConvertDependentParam(uint8_t i);

  MOZ_ALWAYS_INLINE nsresult Invoke();

 public:
  explicit CallMethodHelper(XPCCallContext& ccx)
      : mCallContext(ccx),
        mInvokeResult(NS_ERROR_UNEXPECTED),
        mIFaceInfo(ccx.GetInterface()->GetInterfaceInfo()),
        mMethodInfo(nullptr),
        mCallee(ccx.GetTearOff()->GetNative()),
        mVTableIndex(ccx.GetMethodIndex()),
        mIdxValueId(ccx.GetContext()->GetStringID(XPCJSContext::IDX_VALUE)),
        mJSContextIndex(UINT8_MAX),
        mOptArgcIndex(UINT8_MAX),
        mArgv(ccx.GetArgv()),
        mArgc(ccx.GetArgc())

  {
    // Success checked later.
    mIFaceInfo->GetMethodInfo(mVTableIndex, &mMethodInfo);
  }

  ~CallMethodHelper();

  MOZ_ALWAYS_INLINE bool Call();

  // Trace implementation so we can put our CallMethodHelper in a Rooted<T>.
  void trace(JSTracer* aTrc);
};

// static
bool XPCWrappedNative::CallMethod(XPCCallContext& ccx,
                                  CallMode mode /*= CALL_METHOD */) {
  nsresult rv = ccx.CanCallNow();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_rv_fail_b(NS_FAILED(rv) ? 1 : 0) != 0) {
#else
  if (NS_FAILED(rv)) {
#endif
    return Throw(rv, ccx);
  }

  JS::Rooted<CallMethodHelper> helper(ccx, /* init = */ ccx);
  return helper.get().Call();
}

bool CallMethodHelper::Call() {
  mCallContext.SetRetVal(JS::UndefinedValue());

  mCallContext.GetContext()->SetPendingException(nullptr);

  using Flags = js::ProfilingStackFrame::Flags;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn2_is_qi_vtable(static_cast<uint32_t>(mVTableIndex)) != 0) {
#else
  if (mVTableIndex == 0) {
#endif
    AUTO_PROFILER_LABEL_DYNAMIC_FAST(mIFaceInfo->Name(), "QueryInterface", DOM,
                                     mCallContext.GetJSContext(),
                                     uint32_t(Flags::STRING_TEMPLATE_METHOD) |
                                         uint32_t(Flags::RELEVANT_FOR_JS));

    return QueryInterfaceFastPath();
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_no_method_info(mMethodInfo ? 1 : 0) != 0) {
#else
  if (!mMethodInfo) {
#endif
    Throw(NS_ERROR_XPC_CANT_GET_METHOD_INFO, mCallContext);
    return false;
  }

  // Add profiler labels matching the WebIDL profiler labels,
  // which also use the DOM category.
  Flags templateFlag = Flags::STRING_TEMPLATE_METHOD;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn8_is_getter(mMethodInfo->IsGetter() ? 1 : 0) != 0) {
#else
  if (mMethodInfo->IsGetter()) {
#endif
    templateFlag = Flags::STRING_TEMPLATE_GETTER;
  }
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn9_is_setter(mMethodInfo->IsSetter() ? 1 : 0) != 0) {
#else
  if (mMethodInfo->IsSetter()) {
#endif
    templateFlag = Flags::STRING_TEMPLATE_SETTER;
  }
  AUTO_PROFILER_LABEL_DYNAMIC_FAST(
      mIFaceInfo->Name(), mMethodInfo->NameOrDescription(), DOM,
      mCallContext.GetJSContext(),
      uint32_t(templateFlag) | uint32_t(Flags::RELEVANT_FOR_JS));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn9_init_params_fail(InitializeDispatchParams() ? 1 : 0) != 0) {
#else
  if (!InitializeDispatchParams()) {
#endif
    return false;
  }

  // Iterate through the params doing conversions of independent params only.
  // When we later convert the dependent params (if any) we will know that
  // the params upon which they depend will have already been converted -
  // regardless of ordering.
  bool foundDependentParam = false;
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn9_conv_indep_fail(ConvertIndependentParams(&foundDependentParam) ? 1 : 0) != 0) {
#else
  if (!ConvertIndependentParams(&foundDependentParam)) {
#endif
    return false;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn6_dep_convert_fail(foundDependentParam ? 1 : 0, (foundDependentParam && ConvertDependentParams()) ? 1 : 0) != 0) {
#else
  if (foundDependentParam && !ConvertDependentParams()) {
#endif
    return false;
  }

  mInvokeResult = Invoke();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn9_exc_pending(JS_IsExceptionPending(mCallContext) ? 1 : 0) != 0) {
#else
  if (JS_IsExceptionPending(mCallContext)) {
#endif
    return false;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn9_invoke_fail_a(NS_FAILED(mInvokeResult) ? 1 : 0) != 0) {
#else
  if (NS_FAILED(mInvokeResult)) {
#endif
    ThrowBadResult(mInvokeResult, mCallContext);
    return false;
  }

  return GatherAndConvertResults();
}

CallMethodHelper::~CallMethodHelper() {
  for (nsXPTCVariant& param : mDispatchParams) {
    uint32_t arraylen = 0;
    if (!GetArraySizeFromParam(param.type, UndefinedHandleValue, &arraylen)) {
      continue;
    }

    xpc::DestructValue(param.type, &param.val, arraylen);
  }
}

bool CallMethodHelper::GetArraySizeFromParam(const nsXPTType& type,
                                             HandleValue maybeArray,
                                             uint32_t* result) {
  if (type.Tag() != nsXPTType::T_LEGACY_ARRAY &&
      type.Tag() != nsXPTType::T_PSTRING_SIZE_IS &&
      type.Tag() != nsXPTType::T_PWSTRING_SIZE_IS) {
    *result = 0;
    return true;
  }

  uint8_t argnum = type.ArgNum();
  uint32_t* lengthp = &GetDispatchParam(argnum)->val.u32;

  // TODO fixup the various exceptions that are thrown

  // If the array length wasn't passed, it might have been listed as optional.
  // When converting arguments from JS to C++, we pass the array as
  // |maybeArray|, and give ourselves the chance to infer the length. Once we
  // have it, we stick it in the right slot so that we can find it again when
  // cleaning up the params. from the array.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn5_optional_arr_arg(static_cast<uint64_t>(argnum), static_cast<uint64_t>(mArgc), maybeArray.isObject() ? 1 : 0) != 0) {
#else
  if (argnum >= mArgc && maybeArray.isObject()) {
#endif
    MOZ_ASSERT(mMethodInfo->Param(argnum).IsOptional());
    RootedObject arrayOrNull(mCallContext, &maybeArray.toObject());

    bool isArray;
    bool ok = false;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn6_is_array_obj(JS::IsArrayObject(mCallContext, maybeArray, &isArray) ? (isArray ? 1 : 0) : -1) != 0) {
#else
    if (JS::IsArrayObject(mCallContext, maybeArray, &isArray) && isArray) {
#endif
      ok = JS::GetArrayLength(mCallContext, arrayOrNull, lengthp);
    } else if (JS_IsTypedArrayObject(&maybeArray.toObject())) {
      size_t len = JS_GetTypedArrayLength(&maybeArray.toObject());
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn2_len_fits_u32(static_cast<uint64_t>(len)) != 0) {
#else
      if (len <= UINT32_MAX) {
#endif
        *lengthp = len;
        ok = true;
      }
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn9_not_ok(ok ? 1 : 0) != 0) {
#else
    if (!ok) {
#endif
      return Throw(NS_ERROR_XPC_CANT_CONVERT_OBJECT_TO_ARRAY, mCallContext);
    }
  }

  *result = *lengthp;
  return true;
}

bool CallMethodHelper::GetInterfaceTypeFromParam(const nsXPTType& type,
                                                 nsID* result) const {
  result->Clear();

  const nsXPTType& inner = type.InnermostType();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn4_is_iface_tag(
          static_cast<uint32_t>(inner.Tag()),
          static_cast<uint32_t>(nsXPTType::T_INTERFACE)) != 0) {
#else
  if (inner.Tag() == nsXPTType::T_INTERFACE) {
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn9_no_inner_iface(inner.GetInterface() ? 1 : 0) != 0) {
#else
    if (!inner.GetInterface()) {
#endif
      return Throw(NS_ERROR_XPC_CANT_GET_PARAM_IFACE_INFO, mCallContext);
    }

    *result = inner.GetInterface()->IID();
  } else if (inner.Tag() == nsXPTType::T_INTERFACE_IS) {
    const nsXPTCVariant* param = GetDispatchParam(inner.ArgNum());
    if (param->type.Tag() != nsXPTType::T_NSID &&
        param->type.Tag() != nsXPTType::T_NSIDPTR) {
      return Throw(NS_ERROR_UNEXPECTED, mCallContext);
    }

    const void* ptr = &param->val;
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn4_is_nsidptr_tag(
            static_cast<uint32_t>(param->type.Tag()),
            static_cast<uint32_t>(nsXPTType::T_NSIDPTR)) != 0) {
#else
    if (param->type.Tag() == nsXPTType::T_NSIDPTR) {
#endif
      ptr = *static_cast<nsID* const*>(ptr);
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn9_no_ptr(ptr ? 1 : 0) != 0) {
#else
    if (!ptr) {
#endif
      return ThrowBadParam(NS_ERROR_XPC_CANT_GET_PARAM_IFACE_INFO,
                           inner.ArgNum(), mCallContext);
    }

    *result = *static_cast<const nsID*>(ptr);
  }
  return true;
}

bool CallMethodHelper::GetOutParamSource(uint8_t paramIndex,
                                         MutableHandleValue srcp) const {
  const nsXPTParamInfo& paramInfo = mMethodInfo->Param(paramIndex);
  bool isRetval = &paramInfo == mMethodInfo->GetRetval();

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn5_out_not_retval(paramInfo.IsOut() ? 1 : 0, isRetval ? 1 : 0) != 0) {
#else
  if (paramInfo.IsOut() && !isRetval) {
#endif
    MOZ_ASSERT(paramIndex < mArgc || paramInfo.IsOptional(),
               "Expected either enough arguments or an optional argument");
    Value arg = paramIndex < mArgc ? mArgv[paramIndex] : JS::NullValue();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn2_has_param_arg(static_cast<uint32_t>(paramIndex),
                                 static_cast<uint32_t>(mArgc)) != 0) {
#else
    if (paramIndex < mArgc) {
#endif
      RootedObject obj(mCallContext);
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn9_not_prim(arg.isPrimitive() ? 1 : 0) != 0) {
#else
      if (!arg.isPrimitive()) {
#endif
        obj = &arg.toObject();
      }
      if (!obj || !JS_GetPropertyById(mCallContext, obj, mIdxValueId, srcp)) {
        // Explicitly passed in unusable value for out param.  Note
        // that if i >= mArgc we already know that |arg| is JS::NullValue(),
        // and that's ok.
        ThrowBadParam(NS_ERROR_XPC_NEED_OUT_OBJECT, paramIndex, mCallContext);
        return false;
      }
    }
  }

  return true;
}

bool CallMethodHelper::GatherAndConvertResults() {
  // now we iterate through the native params to gather and convert results
  uint8_t paramCount = mMethodInfo->ParamCount();
  for (uint8_t i = 0; i < paramCount; i++) {
    const nsXPTParamInfo& paramInfo = mMethodInfo->Param(i);
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn9_not_out(paramInfo.IsOut() ? 1 : 0) != 0) {
#else
    if (!paramInfo.IsOut()) {
#endif
      continue;
    }

    const nsXPTType& type = paramInfo.GetType();
    nsXPTCVariant* dp = GetDispatchParam(i);
    RootedValue v(mCallContext, NullValue());

    uint32_t array_count = 0;
    nsID param_iid;
    if (!GetInterfaceTypeFromParam(type, &param_iid) ||
        !GetArraySizeFromParam(type, UndefinedHandleValue, &array_count))
      return false;

    nsresult err;
    if (!XPCConvert::NativeData2JS(mCallContext, &v, &dp->val, type, &param_iid,
                                   array_count, &err)) {
      ThrowBadParam(err, i, mCallContext);
      return false;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn4_is_retval_param(
            reinterpret_cast<uintptr_t>(&paramInfo),
            reinterpret_cast<uintptr_t>(mMethodInfo->GetRetval())) != 0) {
#else
    if (&paramInfo == mMethodInfo->GetRetval()) {
#endif
      mCallContext.SetRetVal(v);
    #ifdef MOZ_FIREBLOOD_GECKO
    } else if (fb_mod_wn4_idx_lt_argc(static_cast<uint64_t>(i), static_cast<uint64_t>(mArgc)) != 0) {
    #else
    } else if (i < mArgc) {
    #endif
      // we actually assured this before doing the invoke
      MOZ_ASSERT(mArgv[i].isObject(), "out var is not object");
      RootedObject obj(mCallContext, &mArgv[i].toObject());
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn10_set_prop_fail(JS_SetPropertyById(mCallContext, obj, mIdxValueId, v) ? 1 : 0) != 0) {
#else
      if (!JS_SetPropertyById(mCallContext, obj, mIdxValueId, v)) {
#endif
        ThrowBadParam(NS_ERROR_XPC_CANT_SET_OUT_VAL, i, mCallContext);
        return false;
      }
    } else {
      MOZ_ASSERT(paramInfo.IsOptional(),
                 "Expected either enough arguments or an optional argument");
    }
  }

  return true;
}

bool CallMethodHelper::QueryInterfaceFastPath() {
  MOZ_ASSERT(mVTableIndex == 0,
             "Using the QI fast-path for a method other than QueryInterface");

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn2_qi_missing_args(static_cast<uint32_t>(mArgc)) != 0) {
#else
  if (mArgc < 1) {
#endif
    Throw(NS_ERROR_XPC_NOT_ENOUGH_ARGS, mCallContext);
    return false;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_arg0_not_obj(mArgv[0].isObject() ? 1 : 0) != 0) {
#else
  if (!mArgv[0].isObject()) {
#endif
    ThrowBadParam(NS_ERROR_XPC_BAD_CONVERT_JS, 0, mCallContext);
    return false;
  }

  JS::RootedValue iidarg(mCallContext, mArgv[0]);
  Maybe<nsID> iid = xpc::JSValue2ID(mCallContext, iidarg);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_no_iid(iid ? 1 : 0) != 0) {
#else
  if (!iid) {
#endif
    ThrowBadParam(NS_ERROR_XPC_BAD_CONVERT_JS, 0, mCallContext);
    return false;
  }

  nsISupports* qiresult = nullptr;
  mInvokeResult = mCallee->QueryInterface(iid.ref(), (void**)&qiresult);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_invoke_fail(NS_FAILED(mInvokeResult) ? 1 : 0) != 0) {
#else
  if (NS_FAILED(mInvokeResult)) {
#endif
    ThrowBadResult(mInvokeResult, mCallContext);
    return false;
  }

  RootedValue v(mCallContext, NullValue());
  nsresult err;
  bool success = XPCConvert::NativeData2JS(mCallContext, &v, &qiresult,
                                           {nsXPTType::T_INTERFACE_IS},
                                           iid.ptr(), 0, &err);
  NS_IF_RELEASE(qiresult);

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_not_success(success ? 1 : 0) != 0) {
#else
  if (!success) {
#endif
    ThrowBadParam(err, 0, mCallContext);
    return false;
  }

  mCallContext.SetRetVal(v);
  return true;
}

bool CallMethodHelper::InitializeDispatchParams() {
  const uint8_t wantsOptArgc = mMethodInfo->WantsOptArgc() ? 1 : 0;
  const uint8_t wantsJSContext = mMethodInfo->WantsContext() ? 1 : 0;
  const uint8_t paramCount = mMethodInfo->ParamCount();
  uint8_t requiredArgs = paramCount;

  // XXX ASSUMES that retval is last arg. The xpidl compiler ensures this.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_has_retval(mMethodInfo->HasRetval() ? 1 : 0) != 0) {
#else
  if (mMethodInfo->HasRetval()) {
#endif
    requiredArgs--;
  }

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn2_check_opt_or_short(static_cast<uint32_t>(mArgc),
                                    static_cast<uint32_t>(requiredArgs),
                                    wantsOptArgc ? 1 : 0) != 0) {
#else
  if (mArgc < requiredArgs || wantsOptArgc) {
#endif
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn10_wants_opt_argc(wantsOptArgc ? 1 : 0) != 0) {
#else
    if (wantsOptArgc) {
#endif
      // The implicit JSContext*, if we have one, comes first.
      mOptArgcIndex = requiredArgs + wantsJSContext;
    }

    // skip over any optional arguments
    while (requiredArgs && mMethodInfo->Param(requiredArgs - 1).IsOptional()) {
      requiredArgs--;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn2_missing_req_args(static_cast<uint32_t>(mArgc),
                                    static_cast<uint32_t>(requiredArgs)) != 0) {
#else
    if (mArgc < requiredArgs) {
#endif
      Throw(NS_ERROR_XPC_NOT_ENOUGH_ARGS, mCallContext);
      return false;
    }
  }

  mJSContextIndex = mMethodInfo->IndexOfJSContext();

  // Allocate enough space in mDispatchParams up-front.
  // XXX(Bug 1631371) Check if this should use a fallible operation as it
  // pretended earlier.
  mDispatchParams.AppendElements(paramCount + wantsJSContext + wantsOptArgc);

  // Initialize each parameter to a valid state (for safe cleanup later).
  for (uint8_t i = 0, paramIdx = 0; i < mDispatchParams.Length(); i++) {
    nsXPTCVariant& dp = mDispatchParams[i];

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn3_is_jscx_param(static_cast<uint32_t>(i),
                                 static_cast<uint32_t>(mJSContextIndex)) != 0) {
#else
    if (i == mJSContextIndex) {
#endif
      // Fill in the JSContext argument
      dp.type = nsXPTType::T_VOID;
      dp.val.p = mCallContext;
    #ifdef MOZ_FIREBLOOD_GECKO
    } else if (fb_mod_wn4_idx_eq_opt(static_cast<uint64_t>(i), static_cast<uint64_t>(mOptArgcIndex)) != 0) {
    #else
    } else if (i == mOptArgcIndex) {
    #endif
      // Fill in the optional_argc argument
      dp.type = nsXPTType::T_U8;
      dp.val.u8 = std::min<uint32_t>(mArgc, paramCount) - requiredArgs;
    } else {
      // Initialize normal arguments.
      const nsXPTParamInfo& param = mMethodInfo->Param(paramIdx);
      dp.type = param.Type();
      xpc::InitializeValue(dp.type, &dp.val);

      // Specify the correct storage/calling semantics. This will also set
      // the `ptr` field to be self-referential.
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_mod_wn10_param_indirect(param.IsIndirect() ? 1 : 0) != 0) {
#else
      if (param.IsIndirect()) {
#endif
        dp.SetIndirect();
      }

      // Advance to the next normal parameter.
      paramIdx++;
    }
  }

  return true;
}

bool CallMethodHelper::ConvertIndependentParams(bool* foundDependentParam) {
  const uint8_t paramCount = mMethodInfo->ParamCount();
  for (uint8_t i = 0; i < paramCount; i++) {
    const nsXPTParamInfo& paramInfo = mMethodInfo->Param(i);

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn10_param_dep(paramInfo.GetType().IsDependent() ? 1 : 0) != 0) {
#else
    if (paramInfo.GetType().IsDependent()) {
#endif
      *foundDependentParam = true;
    } else if (!ConvertIndependentParam(i)) {
      return false;
    }
  }

  return true;
}

bool CallMethodHelper::ConvertIndependentParam(uint8_t i) {
  const nsXPTParamInfo& paramInfo = mMethodInfo->Param(i);
  const nsXPTType& type = paramInfo.Type();
  nsXPTCVariant* dp = GetDispatchParam(i);

  // Even if there's nothing to convert, we still need to examine the
  // JSObject container for out-params. If it's null or otherwise invalid,
  // we want to know before the call, rather than after.
  //
  // This is a no-op for 'in' params.
  RootedValue src(mCallContext);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn10_no_out_src(GetOutParamSource(i, &src) ? 1 : 0) != 0) {
#else
  if (!GetOutParamSource(i, &src)) {
#endif
    return false;
  }

  // All that's left to do is value conversion. Bail early if we don't need
  // to do that.
  if (!paramInfo.IsIn()) {
    return true;
  }

  // Some types usually don't support default values, but we want to handle
  // the default value if IsOptional is true.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn3_missing_opt_arg(static_cast<uint32_t>(i),
                                 static_cast<uint32_t>(mArgc)) != 0) {
#else
  if (i >= mArgc) {
#endif
    MOZ_ASSERT(paramInfo.IsOptional(), "missing non-optional argument!");
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn4_is_nsid_tag(
            static_cast<uint32_t>(type.Tag()),
            static_cast<uint32_t>(nsXPTType::T_NSID)) != 0) {
#else
    if (type.Tag() == nsXPTType::T_NSID) {
#endif
      // Use a default value of the null ID for optional NSID objects.
      dp->ext.nsid.Clear();
      return true;
    }

#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn4_is_array_tag(
            static_cast<uint32_t>(type.Tag()),
            static_cast<uint32_t>(nsXPTType::T_ARRAY)) != 0) {
#else
    if (type.Tag() == nsXPTType::T_ARRAY) {
#endif
      // Use a default value of empty array for optional Array objects.
      dp->ext.array.Clear();
      return true;
    }
  }

  // We're definitely some variety of 'in' now, so there's something to
  // convert. The source value for conversion depends on whether we're
  // dealing with an 'in' or an 'inout' parameter. 'inout' was handled above,
  // so all that's left is 'in'.
  if (!paramInfo.IsOut()) {
    // Handle the 'in' case.
    MOZ_ASSERT(i < mArgc || paramInfo.IsOptional(),
               "Expected either enough arguments or an optional argument");
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn3_has_in_arg(static_cast<uint32_t>(i),
                              static_cast<uint32_t>(mArgc)) != 0) {
#else
    if (i < mArgc) {
#endif
      src = mArgv[i];
    } else if (type.Tag() == nsXPTType::T_JSVAL) {
      src.setUndefined();
    } else {
      src.setNull();
    }
  }

  nsID param_iid = {0};
  const nsXPTType& inner = type.InnermostType();
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn4_is_inner_iface(
          static_cast<uint32_t>(inner.Tag()),
          static_cast<uint32_t>(nsXPTType::T_INTERFACE)) != 0) {
#else
  if (inner.Tag() == nsXPTType::T_INTERFACE) {
#endif
    if (!inner.GetInterface()) {
      return ThrowBadParam(NS_ERROR_XPC_CANT_GET_PARAM_IFACE_INFO, i,
                           mCallContext);
    }
    param_iid = inner.GetInterface()->IID();
  }

  nsresult err;
  if (!XPCConvert::JSData2Native(mCallContext, &dp->val, src, type, &param_iid,
                                 0, &err)) {
    ThrowBadParam(err, i, mCallContext);
    return false;
  }

  return true;
}

bool CallMethodHelper::ConvertDependentParams() {
  const uint8_t paramCount = mMethodInfo->ParamCount();
  for (uint8_t i = 0; i < paramCount; i++) {
    const nsXPTParamInfo& paramInfo = mMethodInfo->Param(i);

    if (!paramInfo.GetType().IsDependent()) {
      continue;
    }
    if (!ConvertDependentParam(i)) {
      return false;
    }
  }

  return true;
}

bool CallMethodHelper::ConvertDependentParam(uint8_t i) {
  const nsXPTParamInfo& paramInfo = mMethodInfo->Param(i);
  const nsXPTType& type = paramInfo.Type();
  nsXPTCVariant* dp = GetDispatchParam(i);

  // Even if there's nothing to convert, we still need to examine the
  // JSObject container for out-params. If it's null or otherwise invalid,
  // we want to know before the call, rather than after.
  //
  // This is a no-op for 'in' params.
  RootedValue src(mCallContext);
  if (!GetOutParamSource(i, &src)) {
    return false;
  }

  // All that's left to do is value conversion. Bail early if we don't need
  // to do that.
  if (!paramInfo.IsIn()) {
    return true;
  }

  // We're definitely some variety of 'in' now, so there's something to
  // convert. The source value for conversion depends on whether we're
  // dealing with an 'in' or an 'inout' parameter. 'inout' was handled above,
  // so all that's left is 'in'.
  if (!paramInfo.IsOut()) {
    // Handle the 'in' case.
    MOZ_ASSERT(i < mArgc || paramInfo.IsOptional(),
               "Expected either enough arguments or an optional argument");
    src = i < mArgc ? mArgv[i] : JS::NullValue();
  }

  nsID param_iid;
  uint32_t array_count;
  if (!GetInterfaceTypeFromParam(type, &param_iid) ||
      !GetArraySizeFromParam(type, src, &array_count))
    return false;

  nsresult err;

  if (!XPCConvert::JSData2Native(mCallContext, &dp->val, src, type, &param_iid,
                                 array_count, &err)) {
    ThrowBadParam(err, i, mCallContext);
    return false;
  }

  return true;
}

nsresult CallMethodHelper::Invoke() {
  uint32_t argc = mDispatchParams.Length();
  nsXPTCVariant* argv = mDispatchParams.Elements();

  return NS_InvokeByIndex(mCallee, mVTableIndex, argc, argv);
}

static void TraceParam(JSTracer* aTrc, void* aVal, const nsXPTType& aType,
                       uint32_t aArrayLen = 0) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn4_is_jsval_tag(
          static_cast<uint32_t>(aType.Tag()),
          static_cast<uint32_t>(nsXPTType::T_JSVAL)) != 0) {
#else
  if (aType.Tag() == nsXPTType::T_JSVAL) {
#endif
    JS::TraceRoot(aTrc, (JS::Value*)aVal, "XPCWrappedNative::CallMethod param");
  } else if (aType.Tag() == nsXPTType::T_ARRAY) {
    auto* array = (xpt::detail::UntypedTArray*)aVal;
    const nsXPTType& elty = aType.ArrayElementType();

    for (uint32_t i = 0; i < array->Length(); ++i) {
      TraceParam(aTrc, elty.ElementPtr(array->Elements(), i), elty);
    }
  } else if (aType.Tag() == nsXPTType::T_LEGACY_ARRAY && *(void**)aVal) {
    const nsXPTType& elty = aType.ArrayElementType();

    for (uint32_t i = 0; i < aArrayLen; ++i) {
      TraceParam(aTrc, elty.ElementPtr(*(void**)aVal, i), elty);
    }
  }
}

void CallMethodHelper::trace(JSTracer* aTrc) {
  // We need to note each of our initialized parameters which contain jsvals.
  for (nsXPTCVariant& param : mDispatchParams) {
    // We only need to trace parameters which have an innermost JSVAL.
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_xpcwn5_tag_not_jsval(static_cast<uint32_t>(param.type.InnermostType().Tag()), static_cast<uint32_t>(nsXPTType::T_JSVAL)) != 0) {
#else
    if (param.type.InnermostType().Tag() != nsXPTType::T_JSVAL) {
#endif
      continue;
    }

    uint32_t arrayLen = 0;
    if (!GetArraySizeFromParam(param.type, UndefinedHandleValue, &arrayLen)) {
      continue;
    }

    TraceParam(aTrc, &param.val, param.type, arrayLen);
  }
}

/***************************************************************************/
// interface methods

JSObject* XPCWrappedNative::GetJSObject() { return GetFlatJSObject(); }

XPCWrappedNative* nsIXPConnectWrappedNative::AsXPCWrappedNative() {
  return static_cast<XPCWrappedNative*>(this);
}

nsresult nsIXPConnectWrappedNative::DebugDump(int16_t depth) {
  return AsXPCWrappedNative()->DebugDump(depth);
}

nsresult XPCWrappedNative::DebugDump(int16_t depth) {
#ifdef DEBUG
  depth--;
  XPC_LOG_ALWAYS(
      ("XPCWrappedNative @ %p with mRefCnt = %" PRIuPTR, this, mRefCnt.get()));
  XPC_LOG_INDENT();

  if (HasProto()) {
    XPCWrappedNativeProto* proto = GetProto();
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn3_dump_proto(static_cast<uint32_t>(depth), proto ? 1 : 0) !=
        0) {
#else
    if (depth && proto) {
#endif
      proto->DebugDump(depth);
    } else {
      XPC_LOG_ALWAYS(("mMaybeProto @ %p", proto));
    }
  } else
    XPC_LOG_ALWAYS(("Scope @ %p", GetScope()));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_wn3_dump_set(static_cast<uint32_t>(depth), mSet ? 1 : 0) != 0) {
#else
  if (depth && mSet) {
#endif
    mSet->DebugDump(depth);
  } else {
    XPC_LOG_ALWAYS(("mSet @ %p", mSet.get()));
  }

  XPC_LOG_ALWAYS(("mFlatJSObject of %p", mFlatJSObject.unbarrieredGetPtr()));
  XPC_LOG_ALWAYS(("mIdentity of %p", mIdentity.get()));
  XPC_LOG_ALWAYS(("mScriptable @ %p", mScriptable.get()));

#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn6_dump_scriptable(static_cast<int32_t>(depth), mScriptable ? 1 : 0) != 0) {
#else
  if (depth && mScriptable) {
#endif
    XPC_LOG_INDENT();
    XPC_LOG_ALWAYS(("mFlags of %x", mScriptable->GetScriptableFlags()));
    XPC_LOG_ALWAYS(("mJSClass @ %p", mScriptable->GetJSClass()));
    XPC_LOG_OUTDENT();
  }
  XPC_LOG_OUTDENT();
#endif
  return NS_OK;
}

/***************************************************************************/

char* XPCWrappedNative::ToString(
    XPCWrappedNativeTearOff* to /* = nullptr */) const {
#ifdef DEBUG
#  define FMT_ADDR " @ 0x%p"
#  define FMT_STR(str) str
#  define PARAM_ADDR(w) , w
#else
#  define FMT_ADDR ""
#  define FMT_STR(str)
#  define PARAM_ADDR(w)
#endif

  UniqueChars sz;
  UniqueChars name;

  nsCOMPtr<nsIXPCScriptable> scr = GetScriptable();
  if (scr) {
    name = JS_smprintf("%s", scr->GetJSClass()->name);
  }
  if (to) {
    const char* fmt = name ? " (%s)" : "%s";
    name = JS_sprintf_append(std::move(name), fmt,
                             to->GetInterface()->GetNameString());
  } else if (!name) {
    XPCNativeSet* set = GetSet();
    XPCNativeInterface** array = set->GetInterfaceArray();
    uint16_t count = set->GetInterfaceCount();
    MOZ_RELEASE_ASSERT(count >= 1, "Expected at least one interface");
    MOZ_ASSERT(*array[0]->GetIID() == NS_GET_IID(nsISupports),
               "The first interface must be nsISupports");

    // The first interface is always nsISupports, so don't print it, unless
    // there are no others.
#ifdef MOZ_FIREBLOOD_GECKO
    int32_t kind = fb_mod_xpcwn2_count_kind(count);
    if (kind == 1) {
      name = JS_sprintf_append(std::move(name), "nsISupports");
    } else if (kind == 2) {
      name =
          JS_sprintf_append(std::move(name), "%s", array[1]->GetNameString());
    } else {
      for (uint16_t i = 1; i < count; i++) {
        const char* fmt = fb_mod_xpcwn2_is_first_extra(i)        ? "(%s"
                          : fb_mod_xpcwn2_is_last_extra(i, count) ? ", %s)"
                                                                  : ", %s";
        name =
            JS_sprintf_append(std::move(name), fmt, array[i]->GetNameString());
      }
    }
#else
    if (count == 1) {
      name = JS_sprintf_append(std::move(name), "nsISupports");
    } else if (count == 2) {
      name =
          JS_sprintf_append(std::move(name), "%s", array[1]->GetNameString());
    } else {
      for (uint16_t i = 1; i < count; i++) {
        const char* fmt = (i == 1)           ? "(%s"
                          : (i == count - 1) ? ", %s)"
                                             : ", %s";
        name =
            JS_sprintf_append(std::move(name), fmt, array[i]->GetNameString());
      }
    }
#endif
  }

  if (!name) {
    return nullptr;
  }
  const char* fmt = "[xpconnect wrapped %s" FMT_ADDR FMT_STR(" (native")
      FMT_ADDR FMT_STR(")") "]";
  if (scr) {
    fmt = "[object %s" FMT_ADDR FMT_STR(" (native") FMT_ADDR FMT_STR(")") "]";
  }
  sz =
      JS_smprintf(fmt, name.get() PARAM_ADDR(this) PARAM_ADDR(mIdentity.get()));

  return sz.release();

#undef FMT_ADDR
#undef PARAM_ADDR
}

/***************************************************************************/

#ifdef XPC_CHECK_CLASSINFO_CLAIMS
static void DEBUG_CheckClassInfoClaims(XPCWrappedNative* wrapper) {
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_mod_xpcwn5_no_wrap_or_ci(wrapper ? 1 : 0, (wrapper && wrapper->GetClassInfo()) ? 1 : 0) != 0) {
#else
  if (!wrapper || !wrapper->GetClassInfo()) {
#endif
    return;
  }

  nsISupports* obj = wrapper->GetIdentityObject();
  XPCNativeSet* set = wrapper->GetSet();
  uint16_t count = set->GetInterfaceCount();
  for (uint16_t i = 0; i < count; i++) {
    nsIClassInfo* clsInfo = wrapper->GetClassInfo();
    XPCNativeInterface* iface = set->GetInterfaceAt(i);
    const nsXPTInterfaceInfo* info = iface->GetInterfaceInfo();
    nsISupports* ptr;

    nsresult rv = obj->QueryInterface(info->IID(), (void**)&ptr);
    if (NS_SUCCEEDED(rv)) {
      NS_RELEASE(ptr);
      continue;
    }
#ifdef MOZ_FIREBLOOD_GECKO
    if (fb_mod_wn3_is_oom(static_cast<uint32_t>(rv),
                          static_cast<uint32_t>(NS_ERROR_OUT_OF_MEMORY)) != 0) {
#else
    if (rv == NS_ERROR_OUT_OF_MEMORY) {
#endif
      continue;
    }

    // Houston, We have a problem...

    char* className = nullptr;
    char* contractID = nullptr;
    const char* interfaceName = info->Name();

    clsInfo->GetContractID(&contractID);
    if (wrapper->GetScriptable()) {
      wrapper->GetScriptable()->GetClassName(&className);
    }

    printf(
        "\n!!! Object's nsIClassInfo lies about its interfaces!!!\n"
        "   classname: %s \n"
        "   contractid: %s \n"
        "   unimplemented interface name: %s\n\n",
        className ? className : "<unknown>",
        contractID ? contractID : "<unknown>", interfaceName);

    if (className) {
      free(className);
    }
    if (contractID) {
      free(contractID);
    }
  }
}
#endif
