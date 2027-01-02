/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "ErrorList.h"
#include "TextEditor.h"

#include "AutoClonedRangeArray.h"
#include "EditAction.h"
#include "EditorDOMPoint.h"
#include "EditorUtils.h"
#include "HTMLEditor.h"

#include "mozilla/Assertions.h"
#include "mozilla/Logging.h"
#include "mozilla/LookAndFeel.h"
#include "mozilla/Preferences.h"
#include "mozilla/StaticPrefs_editor.h"
#include "mozilla/TextComposition.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/HTMLBRElement.h"
#include "mozilla/dom/NodeFilterBinding.h"
#include "mozilla/dom/NodeIterator.h"
#include "mozilla/dom/Selection.h"

#include "nsAString.h"
#include "nsCOMPtr.h"
#include "nsCRT.h"
#include "nsCRTGlue.h"
#include "nsComponentManagerUtils.h"
#include "nsContentUtils.h"
#include "nsDebug.h"
#include "nsError.h"
#include "nsGkAtoms.h"
#include "mozilla/dom/ContentList.h"
#include "mozilla/Utf16.h"
#include "nsIContent.h"
#include "nsINode.h"
#include "nsISupports.h"
#include "nsLiteralString.h"
#include "nsNameSpaceManager.h"
#include "nsPrintfCString.h"
#include "nsTextNode.h"
#include "nsUnicharUtils.h"
#ifdef MOZ_FIREBLOOD_GECKO
#  include "fireblood_gecko.h"
#endif

namespace mozilla {

extern LazyLogModule gTextInputLog;  // Defined in EditorBase.cpp

using namespace dom;

#define CANCEL_OPERATION_AND_RETURN_EDIT_ACTION_RESULT_IF_READONLY \
  if (IsReadonly()) {                                              \
    return EditActionResult::CanceledResult();                     \
  }

void TextEditor::OnStartToHandleTopLevelEditSubAction(
    EditSubAction aTopLevelEditSubAction,
    nsIEditor::EDirection aDirectionOfTopLevelEditSubAction, ErrorResult& aRv) {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(!aRv.Failed());

  EditorBase::OnStartToHandleTopLevelEditSubAction(
      aTopLevelEditSubAction, aDirectionOfTopLevelEditSubAction, aRv);

  MOZ_ASSERT(GetTopLevelEditSubAction() == aTopLevelEditSubAction);
  MOZ_ASSERT(GetDirectionOfTopLevelEditSubAction() ==
             aDirectionOfTopLevelEditSubAction);

  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_start_destroyed(Destroyed() ? 1 : 0)
#else
          Destroyed()
#endif
              )) {
    aRv.Throw(NS_ERROR_EDITOR_DESTROYED);
    return;
  }

  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_start_no_init(mInitSucceeded ? 1 : 0)
#else
          !mInitSucceeded
#endif
              )) {
    return;
  }

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_start_is_set_text(
          aTopLevelEditSubAction == EditSubAction::eSetText ? 1 : 0)
#else
      aTopLevelEditSubAction == EditSubAction::eSetText
#endif
  ) {
    // SetText replaces all text, so spell checker handles starting from the
    // start of new value.
    SetSpellCheckRestartPoint(EditorDOMPoint(mRootElement, 0));
    return;
  }

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_start_is_insert(
          aTopLevelEditSubAction == EditSubAction::eInsertText ? 1 : 0,
          aTopLevelEditSubAction == EditSubAction::eInsertTextComingFromIME
              ? 1
              : 0)
#else
      aTopLevelEditSubAction == EditSubAction::eInsertText ||
      aTopLevelEditSubAction == EditSubAction::eInsertTextComingFromIME
#endif
  ) {
    // For spell checker, previous selected node should be text node if
    // possible. If anchor is root of editor, it may become invalid offset
    // after inserting text.
    const EditorRawDOMPoint point =
        FindBetterInsertionPoint(EditorRawDOMPoint(SelectionRef().AnchorRef()));
    if (point.IsSet()) {
      SetSpellCheckRestartPoint(point);
      return;
    }
    NS_WARNING("TextEditor::FindBetterInsertionPoint() failed, but ignored");
  }
  if (SelectionRef().AnchorRef().IsSet()) {
    SetSpellCheckRestartPoint(EditorRawDOMPoint(SelectionRef().AnchorRef()));
  }
}

nsresult TextEditor::OnEndHandlingTopLevelEditSubAction() {
  MOZ_ASSERT(IsTopLevelEditSubActionDataAvailable());

  nsresult rv;
  while (true) {
    if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
            fb_widget_tesah2_end_destroyed(Destroyed() ? 1 : 0)
#else
            Destroyed()
#endif
                )) {
      rv = NS_ERROR_EDITOR_DESTROYED;
      break;
    }

    // XXX Probably, we should spellcheck again after edit action (not top-level
    //     sub-action) is handled because the ranges can be referred only by
    //     users.
    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_end_spell_fail(
            NS_FAILED(rv = HandleInlineSpellCheckAfterEdit()) ? 1 : 0)
#else
        NS_FAILED(rv = HandleInlineSpellCheckAfterEdit())
#endif
    ) {
      NS_WARNING("TextEditor::HandleInlineSpellCheckAfterEdit() failed");
      break;
    }

    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_end_need_br(IsSingleLineEditor() ? 1 : 0) &&
#else
        !IsSingleLineEditor() &&
#endif
        NS_FAILED(rv = EnsurePaddingBRElementInMultilineEditor())) {
      NS_WARNING(
          "EditorBase::EnsurePaddingBRElementInMultilineEditor() failed");
      break;
    }

    rv = EnsureCaretNotAtEndOfTextNode();
    if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
            fb_widget_tesah2_end_caret_dest(
                static_cast<int32_t>(rv),
                static_cast<int32_t>(NS_ERROR_EDITOR_DESTROYED))
#else
            rv == NS_ERROR_EDITOR_DESTROYED
#endif
                )) {
      break;
    }
    NS_WARNING_ASSERTION(
        NS_SUCCEEDED(rv),
        "TextEditor::EnsureCaretNotAtEndOfTextNode() failed, but ignored");
    rv = NS_OK;
    break;
  }
  DebugOnly<nsresult> rvIgnored =
      EditorBase::OnEndHandlingTopLevelEditSubAction();
  NS_WARNING_ASSERTION(
      NS_SUCCEEDED(rvIgnored),
      "EditorBase::OnEndHandlingTopLevelEditSubAction() failed, but ignored");
  MOZ_ASSERT(!GetTopLevelEditSubAction());
  MOZ_ASSERT(GetDirectionOfTopLevelEditSubAction() == eNone);
  return rv;
}

nsresult TextEditor::InsertLineBreakAsSubAction() {
  MOZ_ASSERT(IsEditActionDataAvailable());

  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilb_no_init(mInitSucceeded ? 1 : 0)
#else
          !mInitSucceeded
#endif
              )) {
    return NS_ERROR_NOT_INITIALIZED;
  }

  IgnoredErrorResult ignoredError;
  AutoEditSubActionNotifier startToHandleEditSubAction(
      *this, EditSubAction::eInsertLineBreak, nsIEditor::eNext, ignoredError);
  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilb_dest_err(
              ignoredError.ErrorCodeIs(NS_ERROR_EDITOR_DESTROYED) ? 1 : 0)
#else
          ignoredError.ErrorCodeIs(NS_ERROR_EDITOR_DESTROYED)
#endif
              )) {
    return ignoredError.StealNSResult();
  }
  NS_WARNING_ASSERTION(
      !ignoredError.Failed(),
      "TextEditor::OnStartToHandleTopLevelEditSubAction() failed, but ignored");

  Result<EditActionResult, nsresult> result =
      InsertLineFeedCharacterAtSelection();
  if (MOZ_UNLIKELY(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilb_res_err(result.isErr() ? 1 : 0)
#else
          result.isErr()
#endif
              )) {
    NS_WARNING(
        "TextEditor::InsertLineFeedCharacterAtSelection() failed, but ignored");
    return result.unwrapErr();
  }
  return NS_OK;
}

Result<EditActionResult, nsresult>
TextEditor::InsertLineFeedCharacterAtSelection() {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(!IsSingleLineEditor());

  UndefineCaretBidiLevel();

  CANCEL_OPERATION_AND_RETURN_EDIT_ACTION_RESULT_IF_READONLY

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_ilf_has_max(mMaxTextLength)
#else
      mMaxTextLength >= 0
#endif
  ) {
    nsAutoString insertionString(u"\n"_ns);
    Result<EditActionResult, nsresult> result =
        MaybeTruncateInsertionStringForMaxLength(insertionString);
    if (MOZ_UNLIKELY(
#ifdef MOZ_FIREBLOOD_GECKO
            fb_widget_tesah2_ilf_res_err(result.isErr() ? 1 : 0)
#else
            result.isErr()
#endif
                )) {
      NS_WARNING(
          "TextEditor::MaybeTruncateInsertionStringForMaxLength() failed");
      return result;
    }
    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_ilf_handled(result.inspect().Handled() ? 1 : 0)
#else
        result.inspect().Handled()
#endif
    ) {
      // Don't return as handled since we stopped inserting the line break.
      return EditActionResult::CanceledResult();
    }
  }

  // if the selection isn't collapsed, delete it.
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_ilf_not_collapsed(SelectionRef().IsCollapsed() ? 1 : 0)
#else
      !SelectionRef().IsCollapsed()
#endif
  ) {
    nsresult rv =
        DeleteSelectionAsSubAction(nsIEditor::eNone, nsIEditor::eNoStrip);
    if (NS_FAILED(rv)) {
      NS_WARNING(
          "EditorBase::DeleteSelectionAsSubAction(eNone, eNoStrip) failed");
      return Err(rv);
    }
  }

  const auto pointToInsert = GetFirstSelectionStartPoint<EditorDOMPoint>();
  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilf_no_point(pointToInsert.IsSet() ? 1 : 0)
#else
          !pointToInsert.IsSet()
#endif
              )) {
    return Err(NS_ERROR_FAILURE);
  }
  MOZ_ASSERT(pointToInsert.IsSetAndValid());
  MOZ_ASSERT(!pointToInsert.IsContainerHTMLElement(nsGkAtoms::br));

  // Insert a linefeed character.
  Result<InsertTextResult, nsresult> insertTextResult =
      InsertTextWithTransaction(u"\n"_ns, pointToInsert,
                                InsertTextTo::ExistingTextNodeIfAvailable,
                                InsertTextFor::NormalText);
  if (MOZ_UNLIKELY(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilf_ins_err(insertTextResult.isErr() ? 1 : 0)
#else
          insertTextResult.isErr()
#endif
              )) {
    NS_WARNING("TextEditor::InsertTextWithTransaction(\"\\n\") failed");
    return insertTextResult.propagateErr();
  }
  insertTextResult.inspect().IgnoreCaretPointSuggestion();
  EditorDOMPoint pointToPutCaret =
      insertTextResult.inspect().Handled()
          ? insertTextResult.inspect().EndOfInsertedTextRef()
          : pointToInsert;
  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_ilf_bad_caret(pointToPutCaret.IsSetAndValid() ? 1 : 0)
#else
          !pointToPutCaret.IsSetAndValid()
#endif
              )) {
    return Err(NS_ERROR_FAILURE);
  }
  // XXX I don't think we still need this.  This must have been required when
  //     `<textarea>` was implemented with text nodes and `<br>` elements.
  // We want the caret to stick to the content on the "right".  We want the
  // caret to stick to whatever is past the break.  This is because the break is
  // on the same line we were on, but the next content will be on the following
  // line.
  pointToPutCaret.SetInterlinePosition(InterlinePosition::StartOfNextLine);
  nsresult rv = CollapseSelectionTo(pointToPutCaret);
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_ilf_coll_fail(NS_FAILED(rv) ? 1 : 0)
#else
      NS_FAILED(rv)
#endif
  ) {
    NS_WARNING("EditorBase::CollapseSelectionTo() failed");
    return Err(rv);
  }
  return EditActionResult::HandledResult();
}

nsresult TextEditor::EnsureCaretNotAtEndOfTextNode() {
  MOZ_ASSERT(IsEditActionDataAvailable());

  // If there is no selection ranges, we should set to the end of the editor.
  // This is usually performed in InitEditorContentAndSelection(), however,
  // if the editor is reframed, this may be called by
  // OnEndHandlingTopLevelEditSubAction().
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_widget_tesah_has_sel_ranges(SelectionRef().RangeCount()) != 0) {
#else
  if (SelectionRef().RangeCount()) {
#endif
    return NS_OK;
  }

  nsresult rv = CollapseSelectionToEndOfTextNode();
  if (MOZ_UNLIKELY(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_caret_dest_rv(
              static_cast<int32_t>(rv),
              static_cast<int32_t>(NS_ERROR_EDITOR_DESTROYED))
#else
          rv == NS_ERROR_EDITOR_DESTROYED
#endif
              )) {
    NS_WARNING(
        "TextEditor::CollapseSelectionToEndOfTextNode() caused destroying the "
        "editor");
    return NS_ERROR_EDITOR_DESTROYED;
  }
  NS_WARNING_ASSERTION(
      NS_SUCCEEDED(rv),
      "TextEditor::CollapseSelectionToEndOfTextNode() failed, but ignored");

  return NS_OK;
}

void TextEditor::HandleNewLinesInStringForSingleLineEditor(
    nsString& aString) const {
  static const char16_t kLF = static_cast<char16_t>('\n');
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(aString.FindChar(static_cast<uint16_t>('\r')) == kNotFound);

  // First of all, check if aString contains '\n' since if the string
  // does not include it, we don't need to do nothing here.
  int32_t firstLF = aString.FindChar(kLF, 0);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_widget_tesah_no_lf(firstLF, kNotFound) != 0) {
#else
  if (firstLF == kNotFound) {
#endif
    return;
  }

  switch (mNewlineHandling) {
    case nsIEditor::eNewlinesReplaceWithSpaces:
      // Default of Firefox:
      // Strip trailing newlines first so we don't wind up with trailing spaces
      aString.Trim(LFSTR, false, true);
      aString.ReplaceChar(kLF, ' ');
      break;
    case nsIEditor::eNewlinesStrip:
      aString.StripChar(kLF);
      break;
    case nsIEditor::eNewlinesPasteToFirst:
    default: {
      // we get first *non-empty* line.
      int32_t offset = 0;
      while (firstLF == offset) {
        offset++;
        firstLF = aString.FindChar(kLF, offset);
      }
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_widget_tesah_should_truncate(firstLF) != 0) {
#else
      if (firstLF > 0) {
#endif
        aString.Truncate(firstLF);
      }
#ifdef MOZ_FIREBLOOD_GECKO
      if (fb_widget_tesah_should_cut(offset) != 0) {
#else
      if (offset > 0) {
#endif
        aString.Cut(0, offset);
      }
      break;
    }
    case nsIEditor::eNewlinesReplaceWithCommas:
      // Default of Thunderbird:
      aString.Trim(LFSTR, true, true);
      aString.ReplaceChar(kLF, ',');
      break;
    case nsIEditor::eNewlinesStripSurroundingWhitespace: {
      nsAutoString result;
      uint32_t offset = 0;
      while (offset < aString.Length()) {
        int32_t nextLF = !offset ? firstLF : aString.FindChar(kLF, offset);
        if (
#ifdef MOZ_FIREBLOOD_GECKO
            fb_widget_tesah2_nl_next_neg(nextLF)
#else
            nextLF < 0
#endif
        ) {
          result.Append(nsDependentSubstring(aString, offset));
          break;
        }
        uint32_t wsBegin = nextLF;
        // look backwards for the first non-white-space char
        while (wsBegin > offset && NS_IS_SPACE(aString[wsBegin - 1])) {
          --wsBegin;
        }
#ifdef MOZ_FIREBLOOD_GECKO
        result.Append(nsDependentSubstring(
            aString, offset, fb_widget_tesah2_nl_span_len(wsBegin, offset)));
        offset = fb_widget_tesah2_nl_next_off(nextLF);
#else
        result.Append(nsDependentSubstring(aString, offset, wsBegin - offset));
        offset = nextLF + 1;
#endif
        while (offset < aString.Length() && NS_IS_SPACE(aString[offset])) {
          ++offset;
        }
      }
      aString = std::move(result);
      break;
    }
    case nsIEditor::eNewlinesPasteIntact:
      // even if we're pasting newlines, don't paste leading/trailing ones
      aString.Trim(LFSTR, true, true);
      break;
  }
}

Result<EditActionResult, nsresult> TextEditor::HandleInsertText(
    const nsAString& aInsertionString, InsertTextFor aPurpose) {
  MOZ_ASSERT(IsEditActionDataAvailable());

  MOZ_LOG(
      gTextInputLog, LogLevel::Info,
      ("%p TextEditor::HandleInsertText(aInsertionString=\"%s\", aPurpose=%s)",
       this, NS_ConvertUTF16toUTF8(aInsertionString).get(),
       ToString(aPurpose).c_str()));

  UndefineCaretBidiLevel();

  nsAutoString insertionString(aInsertionString);
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_widget_tesah_need_max_len_check(aInsertionString.IsEmpty() ? 1 : 0,
                                         mMaxTextLength) != 0) {
#else
  if (!aInsertionString.IsEmpty() && mMaxTextLength >= 0) {
#endif
    Result<EditActionResult, nsresult> result =
        MaybeTruncateInsertionStringForMaxLength(insertionString);
    if (MOZ_UNLIKELY(result.isErr())) {
      NS_WARNING(
          "TextEditor::MaybeTruncateInsertionStringForMaxLength() failed");
      EditActionResult unwrappedResult = result.unwrap();
      unwrappedResult.MarkAsHandled();
      return unwrappedResult;
    }
    // If we're exceeding the maxlength when composing IME, we need to clean up
    // the composing text, so we shouldn't return early.
    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_hit_cancel_empty(
            result.inspect().Handled() ? 1 : 0,
            insertionString.IsEmpty() ? 1 : 0,
            NothingToDoIfInsertingEmptyText(aPurpose) ? 1 : 0)
#else
        result.inspect().Handled() && insertionString.IsEmpty() &&
        NothingToDoIfInsertingEmptyText(aPurpose)
#endif
    ) {
      return EditActionResult::CanceledResult();
    }
  }

  uint32_t start = 0;
  if (IsPasswordEditor()) {
    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_hit_pw_comp(
            GetComposition() ? 1 : 0,
            (GetComposition() && GetComposition()->String().IsEmpty()) ? 1 : 0)
#else
        GetComposition() && !GetComposition()->String().IsEmpty()
#endif
    ) {
      start = GetComposition()->ClampedStartOffsetInTextNode();
    } else {
      uint32_t end = 0;
      nsContentUtils::GetSelectionInTextControl(&SelectionRef(), GetRoot(),
                                                start, end);
    }
  }

  // if the selection isn't collapsed, delete it.
#ifdef MOZ_FIREBLOOD_GECKO
  if (fb_widget_tesah_should_delete_sel(
          SelectionRef().IsCollapsed() ? 1 : 0,
          InsertingTextForExtantComposition(aPurpose) ? 1 : 0) != 0) {
#else
  if (!SelectionRef().IsCollapsed() &&
      !InsertingTextForExtantComposition(aPurpose)) {
#endif
    nsresult rv =
        DeleteSelectionAsSubAction(nsIEditor::eNone, nsIEditor::eNoStrip);
    if (NS_FAILED(rv)) {
      NS_WARNING(
          "EditorBase::DeleteSelectionAsSubAction(eNone, eNoStrip) failed");
      return Err(rv);
    }
  }

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_hit_noop_empty(
          aInsertionString.IsEmpty() ? 1 : 0,
          NothingToDoIfInsertingEmptyText(aPurpose) ? 1 : 0)
#else
      aInsertionString.IsEmpty() && NothingToDoIfInsertingEmptyText(aPurpose)
#endif
  ) {
    // HACK: this is a fix for bug 19395
    // I can't outlaw all empty insertions
    // because IME transaction depend on them
    // There is more work to do to make the
    // world safe for IME.
    return EditActionResult::CanceledResult();
  }

  // XXX Why don't we cancel here?  Shouldn't we do this first?
  CANCEL_OPERATION_AND_RETURN_EDIT_ACTION_RESULT_IF_READONLY

  MaybeDoAutoPasswordMasking();

  // People have lots of different ideas about what text fields
  // should do with multiline pastes.  See bugs 21032, 23485, 23485, 50935.
  // The six possible options are:
  // 0. paste newlines intact
  // 1. paste up to the first newline (default)
  // 2. replace newlines with spaces
  // 3. strip newlines
  // 4. replace with commas
  // 5. strip newlines and surrounding white-space
  // So find out what we're expected to do:
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_hit_is_single(IsSingleLineEditor() ? 1 : 0)
#else
      IsSingleLineEditor()
#endif
  ) {
    // XXX Some callers of TextEditor::InsertTextAsAction()  already make the
    //     string use only \n as a linebreaker.  However, they are not hot
    //     path and nsContentUtils::PlatformToDOMLineBreaks() does nothing
    //     if the string doesn't include \r.  So, let's convert linebreakers
    //     here.  Note that there are too many callers of
    //     TextEditor::InsertTextAsAction().  So, it's difficult to keep
    //     maintaining all of them won't reach here without \r nor \r\n.
    // XXX Should we handle do this before truncating the string for
    //     `maxlength`?
    nsContentUtils::PlatformToDOMLineBreaks(insertionString);
    HandleNewLinesInStringForSingleLineEditor(insertionString);
  }

  const auto atStartOfSelection = GetFirstSelectionStartPoint<EditorDOMPoint>();
  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_hit_bad_start(
              atStartOfSelection.IsSetAndValid() ? 1 : 0)
#else
          !atStartOfSelection.IsSetAndValid()
#endif
              )) {
    return Err(NS_ERROR_FAILURE);
  }
  MOZ_ASSERT(!atStartOfSelection.IsContainerHTMLElement(nsGkAtoms::br));

  if (InsertingTextForComposition(aPurpose)) {
    EditorDOMPoint compositionStartPoint =
        GetFirstIMESelectionStartPoint<EditorDOMPoint>();
    if (!compositionStartPoint.IsSet()) {
      compositionStartPoint = FindBetterInsertionPoint(atStartOfSelection);
      NS_WARNING_ASSERTION(
          compositionStartPoint.IsSet(),
          "TextEditor::FindBetterInsertionPoint() failed, but ignored");
    }
    Result<InsertTextResult, nsresult> insertTextResult =
        InsertTextWithTransaction(insertionString, compositionStartPoint,
                                  InsertTextTo::ExistingTextNodeIfAvailable,
                                  aPurpose);
    if (MOZ_UNLIKELY(insertTextResult.isErr())) {
      NS_WARNING("EditorBase::InsertTextWithTransaction() failed");
      return insertTextResult.propagateErr();
    }
    nsresult rv = insertTextResult.unwrap().SuggestCaretPointTo(
        *this, {SuggestCaret::OnlyIfHasSuggestion,
                SuggestCaret::OnlyIfTransactionsAllowedToDoIt,
                SuggestCaret::AndIgnoreTrivialError});
    if (NS_FAILED(rv)) {
      NS_WARNING("CaretPoint::SuggestCaretPointTo() failed");
      return Err(rv);
    }
    NS_WARNING_ASSERTION(
        rv != NS_SUCCESS_EDITOR_BUT_IGNORED_TRIVIAL_ERROR,
        "CaretPoint::SuggestCaretPointTo() failed, but ignored");
  } else {
    MOZ_ASSERT(!InsertingTextForComposition(aPurpose));

    Result<InsertTextResult, nsresult> insertTextResult =
        InsertTextWithTransaction(insertionString, atStartOfSelection,
                                  InsertTextTo::ExistingTextNodeIfAvailable,
                                  aPurpose);
    if (MOZ_UNLIKELY(insertTextResult.isErr())) {
      NS_WARNING("EditorBase::InsertTextWithTransaction() failed");
      return insertTextResult.propagateErr();
    }
    // Ignore caret suggestion because there was
    // AutoTransactionsConserveSelection.
    insertTextResult.inspect().IgnoreCaretPointSuggestion();
    if (insertTextResult.inspect().Handled()) {
      // Make the caret attach to the inserted text, unless this text ends with
      // a LF, in which case make the caret attach to the next line.
      const bool endsWithLF =
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_hit_ends_lf(
              insertionString.IsEmpty() ? 1 : 0,
              (!insertionString.IsEmpty() &&
               insertionString.Last() == nsCRT::LF)
                  ? 1
                  : 0) != 0;
#else
          !insertionString.IsEmpty() && insertionString.Last() == nsCRT::LF;
#endif
      EditorDOMPoint pointToPutCaret =
          insertTextResult.inspect().EndOfInsertedTextRef();
      pointToPutCaret.SetInterlinePosition(
          endsWithLF ? InterlinePosition::StartOfNextLine
                     : InterlinePosition::EndOfLine);
      MOZ_ASSERT(pointToPutCaret.IsInTextNode(),
                 "After inserting text into a text node, insertTextResult "
                 "should return a point in a text node");
      nsresult rv = CollapseSelectionTo(pointToPutCaret);
      if (NS_WARN_IF(rv == NS_ERROR_EDITOR_DESTROYED)) {
        return Err(NS_ERROR_EDITOR_DESTROYED);
      }
      NS_WARNING_ASSERTION(
          NS_SUCCEEDED(rv),
          "EditorBase::CollapseSelectionTo() failed, but ignored");
    }
  }

  // Unmask inputted character(s) if necessary.
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_hit_echo_pw(IsPasswordEditor() ? 1 : 0,
                                   IsMaskingPassword() ? 1 : 0,
                                   CanEchoPasswordNow() ? 1 : 0)
#else
      IsPasswordEditor() && IsMaskingPassword() && CanEchoPasswordNow()
#endif
  ) {
    nsresult rv = SetUnmaskRangeAndNotify(start, insertionString.Length(),
                                          LookAndFeel::GetPasswordMaskDelay());
    if (NS_FAILED(rv)) {
      NS_WARNING("TextEditor::SetUnmaskRangeAndNotify() failed");
      return Err(rv);
    }
    return EditActionResult::HandledResult();
  }

  return EditActionResult::HandledResult();
}

Result<EditActionResult, nsresult> TextEditor::SetTextWithoutTransaction(
    const nsAString& aValue) {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(!IsIMEComposing());
  MOZ_ASSERT(!IsUndoRedoEnabled());
  MOZ_ASSERT(GetEditAction() != EditAction::eReplaceText);
  MOZ_ASSERT(mMaxTextLength < 0);
  MOZ_ASSERT(aValue.FindChar(static_cast<char16_t>('\r')) == kNotFound);

  UndefineCaretBidiLevel();

  // XXX If we're setting value, shouldn't we keep setting the new value here?
  CANCEL_OPERATION_AND_RETURN_EDIT_ACTION_RESULT_IF_READONLY

  MaybeDoAutoPasswordMasking();

  const RefPtr<Text> textNode = GetTextNode();
  MOZ_ASSERT(textNode);

  // We can use this fast path only when:
  //  - we need to insert a text node.
  //  - we need to replace content of existing text node.
  // Additionally, for avoiding odd result, we should check whether we're in
  // usual condition.
  if (!IsSingleLineEditor()) {
    // If we're a multiline text editor, i.e., <textarea>, there is a padding
    // <br> element for empty last line followed by scrollbar/resizer elements.
    // Otherwise, a text node is followed by them.
    if (
#ifdef MOZ_FIREBLOOD_GECKO
        fb_widget_tesah2_stwt_bad_multiline(
            textNode->GetNextSibling() ? 1 : 0,
            (textNode->GetNextSibling() &&
             EditorUtils::IsPaddingBRElementForEmptyLastLine(
                 *textNode->GetNextSibling()))
                ? 1
                : 0)
#else
        !textNode->GetNextSibling() ||
        !EditorUtils::IsPaddingBRElementForEmptyLastLine(
            *textNode->GetNextSibling())
#endif
    ) {
      return EditActionResult::IgnoredResult();
    }
  }

  // XXX Password fields accept line breaks as normal characters with this code.
  //     Is this intentional?
  nsAutoString sanitizedValue(aValue);
  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_stwt_sanitize(IsSingleLineEditor() ? 1 : 0,
                                     IsPasswordEditor() ? 1 : 0)
#else
      IsSingleLineEditor() && !IsPasswordEditor()
#endif
  ) {
    HandleNewLinesInStringForSingleLineEditor(sanitizedValue);
  }

  nsresult rv = SetTextNodeWithoutTransaction(sanitizedValue, *textNode);
  if (NS_FAILED(rv)) {
    NS_WARNING("EditorBase::SetTextNodeWithoutTransaction() failed");
    return Err(rv);
  }

  return EditActionResult::HandledResult();
}

Result<EditActionResult, nsresult> TextEditor::HandleDeleteSelection(
    nsIEditor::EDirection aDirectionAndAmount,
    nsIEditor::EStripWrappers aStripWrappers) {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(aStripWrappers == nsIEditor::eNoStrip);

  UndefineCaretBidiLevel();

  CANCEL_OPERATION_AND_RETURN_EDIT_ACTION_RESULT_IF_READONLY

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_hds_is_empty(IsEmpty() ? 1 : 0)
#else
      IsEmpty()
#endif
  ) {
    return EditActionResult::CanceledResult();
  }
  Result<EditActionResult, nsresult> result =
      HandleDeleteSelectionInternal(aDirectionAndAmount, nsIEditor::eNoStrip);
  // HandleDeleteSelectionInternal() creates SelectionBatcher.  Therefore,
  // quitting from it might cause having destroyed the editor.
  if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_hds_destroyed(Destroyed() ? 1 : 0)
#else
          Destroyed()
#endif
              )) {
    return Err(NS_ERROR_EDITOR_DESTROYED);
  }
  NS_WARNING_ASSERTION(
      result.isOk(),
      "TextEditor::HandleDeleteSelectionInternal(eNoStrip) failed");
  return result;
}

Result<EditActionResult, nsresult> TextEditor::HandleDeleteSelectionInternal(
    nsIEditor::EDirection aDirectionAndAmount,
    nsIEditor::EStripWrappers aStripWrappers) {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(aStripWrappers == nsIEditor::eNoStrip);

  // If the current selection is empty (e.g the user presses backspace with
  // a collapsed selection), then we want to avoid sending the selectstart
  // event to the user, so we hide selection changes. However, we still
  // want to send a single selectionchange event to the document, so we
  // batch the selectionchange events, such that a single event fires after
  // the AutoHideSelectionChanges destructor has been run.
  SelectionBatcher selectionBatcher(SelectionRef(), __FUNCTION__);
  AutoHideSelectionChanges hideSelection(SelectionRef());
  nsAutoScriptBlocker scriptBlocker;

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_hdsi_mask_all(IsPasswordEditor() ? 1 : 0,
                                     IsMaskingPassword() ? 1 : 0)
#else
      IsPasswordEditor() && IsMaskingPassword()
#endif
  ) {
    MaskAllCharacters();
  } else {
    const auto selectionStartPoint =
        GetFirstSelectionStartPoint<EditorRawDOMPoint>();
    if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
            fb_widget_tesah2_hdsi_no_start(selectionStartPoint.IsSet() ? 1 : 0)
#else
            !selectionStartPoint.IsSet()
#endif
                )) {
      return Err(NS_ERROR_FAILURE);
    }

    if (!SelectionRef().IsCollapsed()) {
      AutoClonedSelectionRangeArray rangesToDelete(SelectionRef());
      if (NS_WARN_IF(
#ifdef MOZ_FIREBLOOD_GECKO
              fb_widget_tesah2_hdsi_no_ranges(
                  rangesToDelete.Ranges().IsEmpty() ? 1 : 0)
#else
              rangesToDelete.Ranges().IsEmpty()
#endif
                  )) {
        NS_ASSERTION(false,
                     "For avoiding to throw incompatible exception for "
                     "`execCommand`, fix the caller");
        return Err(NS_ERROR_FAILURE);
      }

      if (const Text* const textNode = GetTextNode()) {
        rangesToDelete.EnsureRangesInTextNode(*textNode);
      }
      rangesToDelete.MaybeExtendAnchorFocusRangeToDeleteAdjacentWhiteSpace(
          *this);

      Result<CaretPoint, nsresult> caretPointOrError =
          DeleteRangesWithTransaction(aDirectionAndAmount, aStripWrappers,
                                      rangesToDelete);
      if (MOZ_UNLIKELY(caretPointOrError.isErr())) {
        NS_WARNING("EditorBase::DeleteRangesWithTransaction() failed");
        return caretPointOrError.propagateErr();
      }
      nsresult rv = caretPointOrError.inspect().SuggestCaretPointTo(
          *this, {SuggestCaret::OnlyIfHasSuggestion,
                  SuggestCaret::OnlyIfTransactionsAllowedToDoIt,
                  SuggestCaret::AndIgnoreTrivialError});
      if (NS_FAILED(rv)) {
        NS_WARNING("CaretPoint::SuggestCaretPointTo() failed");
      }
      NS_WARNING_ASSERTION(
          rv != NS_SUCCESS_EDITOR_BUT_IGNORED_TRIVIAL_ERROR,
          "CaretPoint::SuggestCaretPointTo() failed, but ignored");
      return EditActionResult::HandledResult();
    }

    // Test for distance between caret and text that will be deleted
    AutoCaretBidiLevelManager bidiLevelManager(*this, aDirectionAndAmount,
                                               selectionStartPoint);
    if (MOZ_UNLIKELY(bidiLevelManager.Failed())) {
      NS_WARNING("EditorBase::AutoCaretBidiLevelManager() failed");
      return Err(NS_ERROR_FAILURE);
    }
    bidiLevelManager.MaybeUpdateCaretBidiLevel(*this);
    if (bidiLevelManager.Canceled()) {
      return EditActionResult::CanceledResult();
    }
  }

  AutoClonedSelectionRangeArray rangesToDelete(SelectionRef());
  Result<nsIEditor::EDirection, nsresult> result =
      rangesToDelete.ExtendAnchorFocusRangeFor(*this, aDirectionAndAmount);
  if (result.isErr()) [[unlikely]] {
    // Couldn't extend the range to outside the limiter. Don't warn this nor
    // return error since the user may press Backspace or Delete at start or
    // end of the anonymous <div>.
    return EditActionResult::HandledResult();
  }
  if (const Text* theTextNode = GetTextNode()) {
    rangesToDelete.EnsureRangesInTextNode(*theTextNode);
  }

  Result<CaretPoint, nsresult> caretPointOrError = DeleteRangesWithTransaction(
      result.unwrap(), nsIEditor::eNoStrip, rangesToDelete);
  if (MOZ_UNLIKELY(caretPointOrError.isErr())) {
    NS_WARNING("EditorBase::DeleteRangesWithTransaction(eNoStrip) failed");
    return caretPointOrError.propagateErr();
  }

  nsresult rv = caretPointOrError.inspect().SuggestCaretPointTo(
      *this, {SuggestCaret::OnlyIfHasSuggestion,
              SuggestCaret::OnlyIfTransactionsAllowedToDoIt,
              SuggestCaret::AndIgnoreTrivialError});
  if (NS_FAILED(rv)) {
    NS_WARNING("CaretPoint::SuggestCaretPointTo() failed");
    return Err(rv);
  }
  NS_WARNING_ASSERTION(rv != NS_SUCCESS_EDITOR_BUT_IGNORED_TRIVIAL_ERROR,
                       "CaretPoint::SuggestCaretPointTo() failed, but ignored");

  return EditActionResult::HandledResult();
}

Result<EditActionResult, nsresult>
TextEditor::ComputeValueFromTextNodeAndBRElement(nsAString& aValue) const {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(!IsHTMLEditor());

  Element* anonymousDivElement = GetRoot();
  if (MOZ_UNLIKELY(
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_cv_no_root(anonymousDivElement ? 1 : 0)
#else
          !anonymousDivElement
#endif
              )) {
    // Don't warn this case, this is possible, e.g., 997805.html
    aValue.Truncate();
    return EditActionResult::HandledResult();
  }

  const Text* const textNode = GetTextNode();
  MOZ_ASSERT(textNode);

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_cv_empty_text(textNode->Length())
#else
      !textNode->Length()
#endif
  ) {
    aValue.Truncate();
    return EditActionResult::HandledResult();
  }

  nsIContent* firstChildExceptText = textNode->GetNextSibling();
  // If the DOM tree is unexpected, fall back to the expensive path.
  bool isInput = IsSingleLineEditor();
#ifdef MOZ_FIREBLOOD_GECKO
  if (NS_WARN_IF(fb_widget_tesah2_cv_unexpected(
          isInput ? 1 : 0, firstChildExceptText ? 1 : 0,
          (firstChildExceptText &&
           EditorUtils::IsPaddingBRElementForEmptyLastLine(
               *firstChildExceptText))
              ? 1
              : 0,
          (firstChildExceptText &&
           firstChildExceptText->IsXULElement(nsGkAtoms::scrollbar))
              ? 1
              : 0))) {
#else
  bool isTextarea = !isInput;
  if (NS_WARN_IF(isInput && firstChildExceptText) ||
      NS_WARN_IF(isTextarea && !firstChildExceptText) ||
      NS_WARN_IF(isTextarea &&
                 !EditorUtils::IsPaddingBRElementForEmptyLastLine(
                     *firstChildExceptText) &&
                 !firstChildExceptText->IsXULElement(nsGkAtoms::scrollbar))) {
#endif
    return EditActionResult::IgnoredResult();
  }

  // Otherwise, the text data is the value.
  textNode->GetData(aValue);
  return EditActionResult::HandledResult();
}

Result<EditActionResult, nsresult>
TextEditor::MaybeTruncateInsertionStringForMaxLength(
    nsAString& aInsertionString) {
  MOZ_ASSERT(IsEditActionDataAvailable());
  MOZ_ASSERT(mMaxTextLength >= 0);

  if (
#ifdef MOZ_FIREBLOOD_GECKO
      fb_widget_tesah2_mt_is_ime(IsIMEComposing() ? 1 : 0)
#else
      IsIMEComposing()
#endif
  ) {
    return EditActionResult::IgnoredResult();
  }

  // Ignore user pastes
  switch (GetEditAction()) {
    case EditAction::ePaste:
    case EditAction::ePasteAsQuotation:
    case EditAction::eDrop:
    case EditAction::eReplaceText:
      // EditActionPrinciple() is non-null iff the edit was requested by
      // javascript.
      if (
#ifdef MOZ_FIREBLOOD_GECKO
          fb_widget_tesah2_mt_skip_paste(
              GetEditActionPrincipal() ? 1 : 0,
              StaticPrefs::editor_truncate_user_pastes() ? 1 : 0)
#else
          !GetEditActionPrincipal() &&
          !StaticPrefs::editor_truncate_user_pastes()
#endif
      ) {
        return EditActionResult::IgnoredResult();
      }
      [[fallthrough]];
    default:
      break;
  }

  uint32_t currentLength = UINT32_MAX;
  nsresult rv = GetTextLength(&currentLength);
  if (NS_FAILED(rv)) {
    NS_WARNING("TextEditor::GetTextLength() failed");
    return Err(rv);
  }

  uint32_t selectionStart, selectionEnd;
  nsContentUtils::GetSelectionInTextControl(&SelectionRef(), GetRoot(),
                                            selectionStart, selectionEnd);

  TextComposition* composition = GetComposition();
#ifdef MOZ_FIREBLOOD_GECKO
  const uint32_t kOldCompositionStringLength = fb_widget_tesah2_mt_comp_len(
      composition ? 1 : 0, composition ? composition->String().Length() : 0u);

  const uint32_t kSelectionLength =
      fb_widget_tesah2_mt_sel_len(selectionEnd, selectionStart);
  const uint32_t kNewLength = fb_widget_tesah2_mt_new_len(
      currentLength, kSelectionLength, kOldCompositionStringLength);
  if (fb_widget_tesah2_mt_too_long(kNewLength,
                                   AssertedCast<uint32_t>(mMaxTextLength))) {
    aInsertionString.Truncate();  // Too long, we cannot accept new character.
    return EditActionResult::HandledResult();
  }

  if (fb_widget_tesah2_mt_fits(aInsertionString.Length(), kNewLength,
                               AssertedCast<uint32_t>(mMaxTextLength))) {
    return EditActionResult::IgnoredResult();  // Enough short string.
  }

  int32_t newInsertionStringLength =
      fb_widget_tesah2_mt_trunc_len(mMaxTextLength, kNewLength);
  MOZ_ASSERT(newInsertionStringLength > 0);
  char16_t maybeHighSurrogate =
      aInsertionString.CharAt(newInsertionStringLength - 1);
  char16_t maybeLowSurrogate =
      aInsertionString.CharAt(newInsertionStringLength);
  // Don't split the surrogate pair.
  newInsertionStringLength = fb_widget_tesah2_mt_surr_adjust(
      newInsertionStringLength,
      mozilla::IsSurrogatePair(maybeHighSurrogate, maybeLowSurrogate) ? 1 : 0);
#else
  const uint32_t kOldCompositionStringLength =
      composition ? composition->String().Length() : 0;

  const uint32_t kSelectionLength = selectionEnd - selectionStart;
  // XXX This computation must be wrong.  If we'll support non-collapsed
  //     selection even during composition for Korean IME, kSelectionLength
  //     is part of kOldCompositionStringLength.
  const uint32_t kNewLength =
      currentLength - kSelectionLength - kOldCompositionStringLength;
  if (kNewLength >= AssertedCast<uint32_t>(mMaxTextLength)) {
    aInsertionString.Truncate();  // Too long, we cannot accept new character.
    return EditActionResult::HandledResult();
  }

  if (aInsertionString.Length() + kNewLength <=
      AssertedCast<uint32_t>(mMaxTextLength)) {
    return EditActionResult::IgnoredResult();  // Enough short string.
  }

  int32_t newInsertionStringLength = mMaxTextLength - kNewLength;
  MOZ_ASSERT(newInsertionStringLength > 0);
  char16_t maybeHighSurrogate =
      aInsertionString.CharAt(newInsertionStringLength - 1);
  char16_t maybeLowSurrogate =
      aInsertionString.CharAt(newInsertionStringLength);
  // Don't split the surrogate pair.
  if (mozilla::IsSurrogatePair(maybeHighSurrogate, maybeLowSurrogate)) {
    newInsertionStringLength--;
  }
#endif
  // XXX What should we do if we're removing IVS but its preceding
  //     character won't be removed?
  aInsertionString.Truncate(newInsertionStringLength);
  return EditActionResult::HandledResult();
}

bool TextEditor::CanEchoPasswordNow() const {
#ifdef MOZ_FIREBLOOD_GECKO
  return fb_widget_tesah2_can_echo_pw(
             LookAndFeel::GetEchoPassword() ? 1 : 0,
             EchoingPasswordPrevented() ? 1 : 0,
             GetEditAction() == EditAction::eDrop ? 1 : 0,
             GetEditAction() == EditAction::ePaste ? 1 : 0) != 0;
#else
  if (!LookAndFeel::GetEchoPassword() || EchoingPasswordPrevented()) {
    return false;
  }

  return GetEditAction() != EditAction::eDrop &&
         GetEditAction() != EditAction::ePaste;
#endif
}

}  // namespace mozilla
