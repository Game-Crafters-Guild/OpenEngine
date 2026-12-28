#pragma once

#include "Input/KeyCodes.h"
#include "UI/CaretBlink.h"
#include "UI/Controls/BaseField.h"
#include "UI/Controls/Label.h"
#include "UI/ITextMeasurable.h"
#include <vector>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine
{

// TextInput is the low-level single-line text editing control: caret,
// selection, editing sessions, Enter/Escape/blur commit, and text geometry.
// It replaces the previous TextField UI role and is used by higher-level
// typed fields such as TextFieldBase<T> and the various numeric fields.
//
// UIManager performs hit-testing on the rendered box, but TextInput
// delegates focus/tab/keyboard routing to its owning field via the
// focus-proxy mechanism on UIElement. From the outside world focus is
// always expressed in terms of the field (TextField / FloatField /
// IntField / etc.), not the internal editor.
class TextInput : public BaseField, public ITextMeasurable
{
  public:
    TextInput() { SetTextMeasurable(this); }

    // Provide intrinsic text measurement so UIManager/Yoga can size text
    // editors without special-casing TextInput in UIManager.
    void GetTextMeasureInfo(ITextMeasurable::TextMeasureInfo& info,
                            const ResolvedStyle& style) const override
    {
        (void)style;
        info.HasText = true;
        info.Text = GetTextContent();
        info.ExplicitFontSize = 0.0f; // use style.fontSize
    }

    // The text the field draws: the value, or one bullet per code point when masked. The
    // render path, the layout measure and the debug tree all read this, never GetValue().
    const std::string& GetTextContent() const override { return m_Masked ? MaskedText() : GetValue(); }
    TextInput* GetAsTextInput() override { return this; }

    /** Replaces the text and moves the caret to the end with no selection when the text changes. */
    void SetValue(const std::string& value) override;
    void SetValueWithoutNotify(const std::string& value) override;

    /** Masked: the field draws one U+2022 per code point of the value, copy and cut do nothing
        and a double click selects the whole value. The value, the caret and the selection keep
        the byte offsets of the typed text. For a password or a key. */
    void SetMasked(bool masked);
    bool IsMasked() const { return m_Masked; }

    // Input hooks implemented by TextInput
    bool OnChar(unsigned int codepoint) override;
    bool OnKey(int key, int mods, UI::IPlatformApi* platform) override;
    void OnPointerDown(float mouseX, float mouseY,
                       float x, float y, float W, float H,
                       const ResolvedStyle& style, Rendering::Text::FontAtlas* font) override;
    void OnPointerDrag(float mouseX, float mouseY,
                       float x, float y, float W, float H,
                       const ResolvedStyle& style, Rendering::Text::FontAtlas* font) override;

    void OnFocusChanged(bool focused) override;

    // Caret/selection state accessors.
    int GetCaretIndex() const { return m_CaretIndex; }
    // True while the field holds typed text that Enter or the loss of the focus has not committed yet.
    bool HasUncommittedText() const { return m_IsEditing && GetValue() != m_OriginalValue; }
    int GetSelectionStart() const { return m_SelectionStart; }
    int GetSelectionEnd() const { return m_SelectionEnd; }
    float GetCaretForceVisibleUntil() const { return m_CaretForceVisible.Until(); }
    float GetTextScrollX() const { return m_TextScrollX; }

    // Ensure the measure cache is populated for the current value and font.
    // Returns the caret map (X position per UTF-8 byte offset) and metrics.
    // letterSpacingPx is device px, like pixelSize; both key the cache.
    const Rendering::Text::FontAtlas::MeasureResult& EnsureMeasureCache(
        Rendering::Text::FontAtlas* font, float pixelSize, float letterSpacingPx) const;

    // Recompute m_TextScrollX so the caret stays visible. Called by the
    // render path (only for focused fields with overflowing text — it costs
    // a text measure) before glyph emission so glyphs, caret and selection
    // all read the same scroll value within a frame. innerWidth is the
    // content-box width in physical px (pixelSize is the physical font
    // size); the stored scroll is CSS-logical, hence contentScale. Const
    // because it runs from const geometry paths (m_TextScrollX is mutable,
    // like the measure cache).
    void UpdateScrollToCaret(Rendering::Text::FontAtlas* font, float pixelSize,
                             float letterSpacingPx, float innerWidth,
                             float contentScale) const;

    // Snap back to the value start. Used when the text fits or the field is
    // not being edited; costs nothing.
    void ResetTextScroll() const { m_TextScrollX = 0.0f; }

    /** Select all text in the field (selection 0..length, caret at end). */
    void SelectAll();

    // The whole text while the input shows the short form its field set (SetShortForm).
    const std::string* GetWholeTextOfShortForm() const override
    {
        return !m_ShortFormWhole.empty() && GetValue() == m_ShortFormShown ? &m_ShortFormWhole : nullptr;
    }

    // How far the text at rest starts left of the content box, into the left padding, in logical px: the lead its
    // field's fit chose for the text the input shows now (SetRestLead); 0 for any other text.
    float GetRestLeadPx() const { return m_RestLeadPx > 0.0f && GetValue() == m_RestLeadText ? m_RestLeadPx : 0.0f; }

  private:
    template <typename> friend class TextFieldBase;

    // The field shows `shown` as a short or cut form of `whole`. Empty texts clear it. A later text
    // that is not `shown` gives no whole text, so a mixed dash or an editing text never shows one.
    void SetShortForm(std::string shown, std::string whole)
    {
        m_ShortFormShown = std::move(shown);
        m_ShortFormWhole = std::move(whole);
    }
    std::string m_ShortFormShown;
    std::string m_ShortFormWhole;

    // The field's fit starts `text` `leadPx` logical px left of the content box. A later text that is not `text`, such
    // as an editing text, starts at the content box.
    void SetRestLead(std::string text, float leadPx)
    {
        m_RestLeadText = std::move(text);
        m_RestLeadPx = leadPx;
    }
    std::string m_RestLeadText;
    float m_RestLeadPx = 0.0f;

    // How an editing session ended: Enter or focus loss confirms the text, Escape cancels it.
    enum class EditEnd : std::uint8_t
    {
        Confirm,
        Cancel,
    };

    // The typed field's commit step: runs when an editing session ends by Enter, Escape or blur.
    void SetOnCommit(const std::function<void(EditEnd)>& cb) { m_OnCommit = cb; }

    /** The current text becomes the text that Escape restores. An open editing session stays open, so
        Enter and blur still commit. A typed field calls this when its host sets the value during an edit,
        except for a write-back from the field's own ValueChanging. */
    void TakeCurrentTextAsEditingStart() { m_OriginalValue = GetValue(); }

    // caret/selection in UTF-8 byte indices
    int m_CaretIndex = 0;

    bool m_Masked = false;
    // The bullets GetTextContent returns while masked: three bytes per code point of the value.
    mutable std::string m_MaskedText;
    const std::string& MaskedText() const;
    int m_SelectionStart = -1;
    int m_SelectionEnd = -1;

    // Internal horizontal scroll (CSS-logical px) for long single-line
    // content. This is independent of any outer ScrollView; it keeps the
    // caret visible without requiring panel-level horizontal scrolling.
    // Updated by UpdateScrollToCaret from the render path; physical-px
    // consumers (glyph emission, caret/selection overlays) multiply by the
    // content scale, pointer hit-testing uses it raw (logical space).
    mutable float m_TextScrollX = 0.0f;

    // Caret visibility boost stamped after any keyboard or pointer interaction.
    // The render path forces the caret visible while (currentTime < Until()).
    // Marked mutable so it can be updated from const geometry paths when needed.
    mutable UI::CaretForceVisibleDeadline m_CaretForceVisible;

    // Editing session state used for Escape-to-cancel and commit-on-blur/Enter.
    // m_OriginalValue is the text Escape restores: the text at the focus gain, at the first edit, or after a
    // host write that is not made from the typed value's ValueChanging; m_IsEditing tracks an active session.
    std::string m_OriginalValue;
    bool m_IsEditing = false;

    std::function<void(EditEnd)> m_OnCommit;

    // Cached shaping-aware measurement (metrics + caret map) for the current value.
    // This avoids repeated HarfBuzz/FreeType work when UI geometry is rebuilt for
    // reasons unrelated to this field (hover/selection elsewhere, etc.).
    mutable bool m_MeasureCacheValid = false;
    mutable std::uint64_t m_MeasureCacheKey = 0;
    mutable Rendering::Text::FontAtlas::MeasureResult m_MeasureCache;

    // Double-click detection state (used in OnPointerDown).
    std::chrono::steady_clock::time_point m_LastPointerDownTime{};
    float m_LastPointerDownX = 0.0f;

    // A selection a press produced — select-all on focus, or a double-clicked
    // word — must outlive the MouseMove platforms deliver at the press
    // position. Set when such a selection is made, cleared by the first drag
    // that actually leaves the press position.
    bool m_HoldPressSelectionUntilPointerMoves = false;

    /** Select the word under the pointer, with any whitespace trailing it. */
    void SelectWordAt(float mouseX, float x, float y, float W, float H,
                      const ResolvedStyle& style, Rendering::Text::FontAtlas* font);

    void BeginEditingSession();
    void CommitEditing();
    void CancelEditing();
    void BumpCaretForceVisible();

    // A non-empty range is selected. A collapsed pair (start == end) or an
    // unset one (-1) both mean "nothing selected" — rendering, copy and
    // delete-selection all agree on that.
    bool HasSelection() const;

    // Anchor a shift-extend. Extending an existing range keeps its anchor;
    // starting a new one anchors at the caret. Without this, a pair left
    // behind by an earlier interaction would anchor the extend at a position
    // the caret has since moved away from.
    void AnchorSelectionForExtend();

    void ClearSelection();
    bool DeleteSelection(std::string& text);
    void ApplyHostWrite(const std::string& value, bool notify);
    void ResetCaretToEnd();

    // Zero-copy pointer hit-testing geometry, built from the same
    // physical-px shaping the render path uses so caret clicks land on the
    // drawn glyphs at any content scale. The caret map is borrowed from the
    // measure cache (valid until the next measure); an entry's logical
    // screen X is TextOriginX + CaretXByBytePhysical[i] * InvContentScale.
    // TextOriginX is the run origin the caret and selection are PAINTED from,
    // carrying no offset of its own: a pointer-only adjustment would map a
    // click to a caret the user does not see under the pointer. font must be
    // non-null.
    // Const like the other pointer-path geometry (clamps the mutable
    // m_TextScrollX defensively).
    struct PointerGeometry
    {
        const std::vector<float>* CaretXByBytePhysical = nullptr;
        float TextOriginX = 0.0f;
        float InvContentScale = 1.0f;
    };
    PointerGeometry BuildPointerGeometry(const ResolvedStyle& style,
                                         Rendering::Text::FontAtlas* font,
                                         float x, float y, float W, float H) const;
};

// Where a field's trailing suffix label sits (see TextFieldBase::SetSuffix).
enum class SuffixAlignment
{
    AfterText, // immediately after the value text
    FieldEnd,  // pinned to the trailing edge of the field (default)
};

// What a field's suffix says (see TextFieldBase::SetSuffix).
enum class SuffixRole
{
    Unit,    // a unit glyph beside the value ("%", "px"), drawn faint (default)
    Caption, // a word that reads the value ("(north)", "(21 June)"), drawn as readable text
};

namespace UI::Detail
{
// The next number for the id of a field's text input (TextFieldBase::ConfigureEditorIdentity). Defined in
// TextField.cpp: a static member of the class template is one copy per module on Windows, so two modules would
// give the same id to two inputs of one window.
int NextEditorIdNumber();
} // namespace UI::Detail

// Generic typed field backed by a TextInput. This bridges between textual
// editing and a typed value T via parse/format/filter functions.
template <typename T>
class TextFieldBase : public Field<T>
{
  public:
    using ValueType = T;
    using ParseFunction = std::function<bool(const std::string&, T&, bool /*isFinal*/)>;
    using FormatFunction = std::function<std::string(const T&)>;
    using FilterFunction = std::function<std::string(const std::string&, bool /*isFinal*/)>;

    TextFieldBase()
    {
        // Text fields participate in keyboard focus by default. UIManager
        // relies on IsFocusable() when building the tab order and on
        // mouse-down to assign focus; no type-specific heuristics.
        this->SetFocusable(true);
        InitializeTextInput();
    }

    void SetParseFunction(ParseFunction fn) { m_Parse = std::move(fn); }
    void SetFormatFunction(FormatFunction fn) { m_Format = std::move(fn); }
    // Optional alternate formatting shown while the field has focus (e.g.
    // FloatField's full round-trip precision vs the shorter display form).
    // Unset means the displayed text is edited as-is.
    void SetEditFormatFunction(FormatFunction fn) { m_EditFormat = std::move(fn); }
    void SetFilterFunction(FilterFunction fn) { m_Filter = std::move(fn); }

    // Trailing label shown inside the field after the value: a faded unit ("px", "%") or,
    // with SuffixRole::Caption, a readable gloss ("(21 June)"). It is part of the field, not
    // the editable value: a press on it reaches the field. A caption stays on one line: where
    // the field is too narrow it is cut with an ellipsis before the value gives up more than a
    // fraction of a pixel, and resting the pointer on the cut caption shows the whole of it (a
    // truncated label is its own tooltip) unless the field or an element above it carries a
    // tooltip, which answers first. A unit suffix stays visible while editing; a Caption
    // describes the stored value, so it is hidden from focus until the edit ends. An edit that
    // leaves the value as it was brings the caption back at once; one that changes the value
    // keeps it hidden until the host passes the new value's caption here, so the old gloss
    // never shows beside the new value.
    // SetSuffixAlignment controls whether it hugs the value or sits at the field end.
    // Empty clears it.
    void SetSuffix(const std::string& suffix)
    {
        m_SuffixText = suffix;
        if (m_CaptionAwaitsNewText)
        {
            m_CaptionAwaitsNewText = false;
            m_CaptionHiddenWhileEditing = false;
        }
        if (suffix.empty())
        {
            if (m_Suffix)
                m_Suffix->SetText("");
            this->RemoveClass("has-suffix");
            return;
        }
        if (!m_Suffix)
        {
            auto label = std::make_unique<Label>();
            m_Suffix = label.get();
            m_Suffix->AddClass("field-suffix-slot");
            m_Suffix->RequestSubtreeStyleAssetPath("UI/controls/FieldSuffix/FieldSuffix.css", "editor");
            this->AddChild(std::move(label));
            ApplySuffixRole();
        }
        m_Suffix->SetText(m_CaptionHiddenWhileEditing ? std::string() : suffix);
        this->AddClass("has-suffix");
    }

    // A Caption suffix carries information the author reads, so it is drawn at the value's own
    // brightness (UI/controls/FieldSuffix/FieldSuffix.css) rather than as a faint unit glyph.
    void SetSuffixRole(SuffixRole role)
    {
        m_SuffixRole = role;
        ApplySuffixRole();
    }

    // Where the suffix sits along the field: right after the value text, or pinned
    // to the trailing edge of the field (the default).
    void SetSuffixAlignment(SuffixAlignment alignment)
    {
        m_SuffixAlignment = alignment;
        if (alignment == SuffixAlignment::AfterText)
            this->AddClass("suffix-after-text");
        else
            this->RemoveClass("suffix-after-text");
    }

    // Hint text the field shows while it holds no text. It never takes focus or the pointer,
    // and the value never contains it. Empty text hides it. XML attribute: placeholder.
    void SetPlaceholder(const std::string& placeholder)
    {
        if (!m_Placeholder)
        {
            if (placeholder.empty())
                return;
            auto label = std::make_unique<Label>();
            m_Placeholder = label.get();
            m_Placeholder->AddClass("field-placeholder");
            m_Placeholder->RequestSubtreeStyleAssetPath(kPlaceholderStyleAssetPath, "editor");
            this->AddChild(std::move(label));
        }
        m_Placeholder->SetText(placeholder);
        SyncPlaceholderVisibility();
    }

    /** Runs when an edit of the text ends by Enter, Escape or focus loss, after the field sends ValueChanged.
        GetValue() is the committed value, after Escape the start value. It does not run when nothing was edited,
        when the cancel callback takes an Escape, or when an edit that started mixed ends on the mixed dash. */
    void SetOnCommit(std::function<void()> onCommit) { m_OnCommit = std::move(onCommit); }

    /** Runs in place of ValueChanged and the commit callback when an edit ends at its start: Escape after typing,
        or an edit that started mixed and ends on the dash on a field with a commit callback. The field then holds
        the start value and mixed state; the host puts back what its previews wrote. Without it, ValueChanged runs. */
    void SetOnCancel(std::function<void()> onCancel) { m_OnCancel = std::move(onCancel); }

    /** Cancels an edit that a host gesture previewed through this field (an inspector label drag): runs the cancel
        callback. Returns false when there is none; the caller then commits the start value. */
    bool NotifyCancelled()
    {
        if (!m_OnCancel)
            return false;
        m_OnCancel();
        return true;
    }

    // Configure what value empty text should preview while editing and what
    // value should be committed when the user finalizes an empty field.
    void SetEmptyValues(const T& previewEmpty, const T& commitEmpty)
    {
        m_EmptyPreview = previewEmpty;
        m_EmptyCommit = commitEmpty;
    }

    const T& GetValue() const override { return this->m_Value; }

    void SetValue(const T& v) override
    {
        m_Mixed = false;
        m_SuppressCallbacks = true;
        Field<T>::SetValue(v);
        if (!m_NotifyingTypedValue)
        {
            m_EditStartValue = this->m_Value;
            m_EditStartedMixed = false;
        }

        WriteHostValueText();
        m_SuppressCallbacks = false;
        RestoreCaptionIfItDescribesTheValue();
    }

    void SetValueWithoutNotify(const T& v) override
    {
        m_Mixed = false;
        m_SuppressCallbacks = true;
        Field<T>::SetValueWithoutNotify(v);
        if (!m_NotifyingTypedValue)
        {
            m_EditStartValue = this->m_Value;
            m_EditStartedMixed = false;
        }
        RestoreCaptionIfItDescribesTheValue();
        WriteHostValueText();
        m_SuppressCallbacks = false;
    }

    // Shows the mixed dash of a multi-selection whose values differ; the drawer sets the value first. The value
    // stays. An edit that commits a value ends the mixed state; a focus without an edit, an edit that ends on a refused
    // text, or one that ends on the dash on a field with a commit callback, leaves it mixed and commits nothing.
    void SetMixed()
    {
        m_Mixed = true;
        if (!m_NotifyingTypedValue)
            m_EditStartedMixed = true;
        SetTextSuppressed(kMixedText);
    }

    bool IsMixed() const { return m_Mixed; }

  protected:
    // The limits a typed value is held to, applied to every value typing produces (each parsed
    // value and the empty-text value, while typing and on commit), whatever parse function the
    // host installs: a numeric field clamps to its range here, so typed text lands where a drag
    // would and the field shows what its host receives.
    virtual T ConstrainTypedValue(const T& value) const { return value; }

  public:

    // UIManager routes focus and keyboard/pointer input to the Field<T>
    // instance (treated as a BaseField for string fields). Forward these
    // hooks to the embedded TextInput so editing behavior lives there.
    void OnFocusChanged(bool focused) override
    {
        if (m_Text)
        {
            // Swap to the full-precision editing representation before the
            // editor captures its Escape-restore snapshot, so Escape lands
            // back on the same text the session started from.
            if (focused && !m_Mixed && m_EditFormat)
                SetTextSuppressed(m_EditFormat(this->m_Value));
            if (focused)
            {
                m_EditStartValue = this->m_Value;
                m_HasEditStartValue = true;
                m_EditStartedMixed = m_Mixed;
            }
            m_Text->OnFocusChanged(focused);
            if (!focused)
                m_HasEditStartValue = false;
            // Blur without an edit skips the commit path entirely; restore
            // the display formatting either way (no-op when commit already
            // reformatted).
            if (!focused && !m_Mixed && m_Format)
                SetTextSuppressed(m_Format(this->m_Value));
            HideCaptionWhileEditing(focused);
            if (focused)
            {
                // Tab focus selects the whole value on every field. Focus that
                // arrived any other way (a mouse press, or a programmatic focus
                // request) only selects all on fields that opt in, so a click
                // keeps the caret OnPointerDown placed one frame earlier.
                UIManager* owner = this->GetOwnerManager();
                const bool keyboardFocus = owner && owner->IsFocusViaKeyboard();
                if (keyboardFocus || SelectsAllOnMouseFocus())
                    m_Text->SelectAll();
            }
        }
    }

    // A disabled control never activates. Focus and the pointer already skip a
    // disabled element and everything inside it; these gates are the control's
    // own guarantee, so a character that arrives anyway cannot become a typed
    // value its owner refuses to store.
    bool OnChar(unsigned int codepoint) override
    {
        if (!this->IsEnabled())
            return false;
        return m_Text ? m_Text->OnChar(codepoint) : false;
    }

    bool OnKey(int key, int mods, UI::IPlatformApi* platform) override
    {
        if (!this->IsEnabled())
            return false;
        if (m_OnEnter && (key == Input::kKeyCode_Enter || key == Input::kKeyCode_NumPadEnter))
        {
            m_OnEnter();
            return true;
        }
        return m_Text ? m_Text->OnKey(key, mods, platform) : false;
    }

    // Runs on Enter (or NumPad Enter) only, in place of the commit, for a field whose Enter
    // is an action ("send this comment"); the commit callback also fires on blur and Escape.
    void SetOnEnter(std::function<void()> onEnter) { m_OnEnter = std::move(onEnter); }

    /** Select all text in the field (for search boxes, value boxes, etc.). */
    void SelectAll()
    {
        if (m_Text)
            m_Text->SelectAll();
    }

    // Whether focus that did not arrive from the keyboard selects the whole
    // value. Numeric value/property fields default to on: "click and retype" is
    // the IDE convention they are edited with. TextField defaults to off so the
    // click's caret survives, the way a browser text box behaves. Tab focus
    // selects all either way (see OnFocusChanged). Settable per instance so an
    // inspector's free-text field can opt in without a subclass; the XML
    // attribute is selectallonmousefocus.
    void SetSelectsAllOnMouseFocus(bool selectsAll) { m_SelectsAllOnMouseFocus = selectsAll; }
    bool SelectsAllOnMouseFocus() const { return m_SelectsAllOnMouseFocus; }

    void OnPointerDown(float mouseX, float mouseY,
                       float /*x*/, float /*y*/, float /*W*/, float /*H*/,
                       const ResolvedStyle& /*outerStyle*/,
                       Rendering::Text::FontAtlas* font) override
    {
	        if (!this->IsEnabled())
	            return;
	        if (m_Text)
	        {
	            // Use the inner TextInput's layout coordinates and computed style,
	            // not the outer field's. The outer field may have different
	            // padding/position than the TextInput, which would cause caret
	            // placement to drift increasingly off for longer text.
	            float tx = m_Text->GetLayoutX();
	            float ty = m_Text->GetLayoutY();
	            float tw = m_Text->GetLayoutWidth();
	            float th = m_Text->GetLayoutHeight();
	            ResolvedStyle innerStyle = Field<T>::ComputePointerStyle(this->GetOwnerManager(), m_Text);
	            // For TextInput we want pointer-based measurement to use the same
	            // font atlas as rendering. TextInput::OnGeneratePrimitives always
	            // uses UIManager's font atlas,
	            // so prefer the owner's default atlas here instead of any
	            // family-specific atlas resolved for the outer field.
	            UIManager* owner = this->GetOwnerManager();
	            Rendering::Text::FontAtlas* textFont = font;
	            if (owner)
	            {
	                Rendering::Text::FontAtlas* defaultAtlas = owner->GetDefaultFontAtlas();
	                if (defaultAtlas)
	                    textFont = defaultAtlas;
	            }
	            m_Text->OnPointerDown(mouseX, mouseY, tx, ty, tw, th, innerStyle, textFont);
	        }
    }

    void OnPointerDrag(float mouseX, float mouseY,
                       float /*x*/, float /*y*/, float /*W*/, float /*H*/,
                       const ResolvedStyle& /*outerStyle*/,
                       Rendering::Text::FontAtlas* font) override
    {
	        if (!this->IsEnabled())
	            return;
	        if (m_Text)
	        {
	            // Use the inner TextInput's layout coordinates and computed style.
	            float tx = m_Text->GetLayoutX();
	            float ty = m_Text->GetLayoutY();
	            float tw = m_Text->GetLayoutWidth();
	            float th = m_Text->GetLayoutHeight();
	            ResolvedStyle innerStyle = Field<T>::ComputePointerStyle(this->GetOwnerManager(), m_Text);
	            UIManager* owner = this->GetOwnerManager();
	            Rendering::Text::FontAtlas* textFont = font;
	            if (owner)
	            {
	                Rendering::Text::FontAtlas* defaultAtlas = owner->GetDefaultFontAtlas();
	                if (defaultAtlas)
	                    textFont = defaultAtlas;
	            }
	            m_Text->OnPointerDrag(mouseX, mouseY, tx, ty, tw, th, innerStyle, textFont);
	        }
    }

  protected:
    TextInput* GetTextInput() const { return m_Text; }

    // Helper for derived numeric/text fields to configure the embedded
    // TextInput's identity in a consistent way.
    //
    // If idPrefix is non-empty and the TextInput currently has no id,
    // a unique id of the form "<idPrefix><N>" will be assigned. If
    // editorClass is non-empty, it will be added as a class on the
    // TextInput.
    void ConfigureEditorIdentity(const std::string& idPrefix,
                                 const std::string& editorClass)
    {
        TextInput* editor = GetTextInput();
        if (!editor)
            return;

        if (!idPrefix.empty() && editor->GetId().empty())
            editor->SetId(idPrefix + std::to_string(UI::Detail::NextEditorIdNumber()));

        if (!editorClass.empty())
        {
            editor->AddClass(editorClass);
        }
    }

    // Set the embedded editor's displayed text directly, bypassing the
    // format/parse functions and without firing value callbacks. Used by
    // derived fields that decide the displayed string based on runtime
    // layout (e.g. width-aware compacting in FloatField).
    void SetEditorText(const std::string& text)
    {
        SetTextSuppressed(text);
    }

    const std::string& GetEditorText() const
    {
        static const std::string kEmpty;
        return m_Text ? m_Text->GetValue() : kEmpty;
    }

    // The editor shows `shown` as a short or cut form of `whole`, and hover over it shows `whole`.
    // Empty texts clear it.
    void SetEditorShortForm(std::string shown, std::string whole)
    {
        if (m_Text)
            m_Text->SetShortForm(std::move(shown), std::move(whole));
    }

    // The editor starts `text` at rest `leadPx` logical px left of its content box (NumberDisplayFit::GetLeadPx).
    void SetEditorRestLead(std::string text, float leadPx)
    {
        if (m_Text)
            m_Text->SetRestLead(std::move(text), leadPx);
    }

  private:
    static constexpr const char* kPlaceholderStyleAssetPath = "UI/controls/FieldPlaceholder/FieldPlaceholder.css";

    TextInput* m_Text = nullptr;
    Label* m_Suffix = nullptr;
    Label* m_Placeholder = nullptr;
    SuffixAlignment m_SuffixAlignment = SuffixAlignment::FieldEnd;
    SuffixRole m_SuffixRole = SuffixRole::Unit;
    std::string m_SuffixText;
    bool m_CaptionHiddenWhileEditing = false;
    // A commit changed the value: the caption stays hidden until SetSuffix brings the new one.
    bool m_CaptionAwaitsNewText = false;
    // The value when the caption was hidden, the one it describes; typing previews new values
    // into m_Value, so the commit compares against this.
    T m_ValueCaptionDescribes{};

    // A host that clamps a committed value back to the one the caption describes (a latitude typed
    // past 90 while at 90) never passes a new caption; the one it has is right again.
    void RestoreCaptionIfItDescribesTheValue()
    {
        if (!m_CaptionAwaitsNewText || !(this->m_Value == m_ValueCaptionDescribes))
            return;
        m_CaptionAwaitsNewText = false;
        HideCaptionWhileEditing(false);
    }

    // A caption glosses the stored value ("172 (21 June)"), so beside half-typed text ("21 Ju") it
    // would describe a value the field does not hold yet. Unit suffixes are never hidden.
    void HideCaptionWhileEditing(bool hidden)
    {
        hidden = hidden && m_SuffixRole == SuffixRole::Caption;
        if (!hidden && m_CaptionAwaitsNewText)
            return;
        if (hidden == m_CaptionHiddenWhileEditing)
            return;
        m_CaptionHiddenWhileEditing = hidden;
        if (hidden)
            m_ValueCaptionDescribes = this->m_Value;
        if (m_Suffix)
            m_Suffix->SetText(hidden ? std::string() : m_SuffixText);
    }

    void ApplySuffixRole()
    {
        if (!m_Suffix)
            return;
        const bool caption = m_SuffixRole == SuffixRole::Caption;
        if (caption)
        {
            m_Suffix->RemoveClass("field-suffix");
            m_Suffix->AddClass("field-caption");
        }
        else
        {
            m_Suffix->RemoveClass("field-caption");
            m_Suffix->AddClass("field-suffix");
        }
    }
    static constexpr char kMixedText[] = "\xE2\x80\x94";  // U+2014 em dash
    bool m_SuppressCallbacks = false;
    bool m_Mixed = false;
    // The mixed state that an edit ends at when it commits nothing: set at the focus gain, then by each host write that is
    // not a write-back (SetMixed sets it, a value write clears it). Typing ends m_Mixed and not this flag; a commit clears it.
    bool m_EditStartedMixed = false;
    bool m_SelectsAllOnMouseFocus = true;
    std::function<void()> m_OnEnter;
    std::function<void()> m_OnCommit;
    std::function<void()> m_OnCancel;
    ParseFunction m_Parse;
    FormatFunction m_Format;
    FormatFunction m_EditFormat;
    FilterFunction m_Filter;
    T m_EmptyPreview{};
    T m_EmptyCommit{};
    // The value an edit starts from: the focus gain, the last commit, or a host write that is not a write-back.
    // A refused final text restores it; Escape restores its editing text, the same value when that text parses back
    // exactly (with fixed decimals, the rounded value). Without a focus session a refused text keeps the value.
    T m_EditStartValue{};
    bool m_HasEditStartValue = false;
    // True while the ValueChanging of a typed value runs. A host write then is a write-back: it follows the edit and
    // moves neither the start value nor the text Escape restores.
    bool m_NotifyingTypedValue = false;

    // The editor shows a value the host set. During a focus session that text is also the text Escape restores,
    // except for a write-back.
    void WriteHostValueText()
    {
        if (!m_Format)
            return;
        WriteEditorText(m_Format(this->m_Value));
        if (m_Text && m_HasEditStartValue && !m_NotifyingTypedValue)
            m_Text->TakeCurrentTextAsEditingStart();
    }

    // Sends ValueChanging for a typed value. The guard puts back the flag's earlier value, so a handler that throws or
    // a nested call leaves the flag as it was.
    void NotifyTypedValueChanging()
    {
        struct RestoreOnExit
        {
            bool& Flag;
            bool Earlier;
            ~RestoreOnExit() { Flag = Earlier; }
        } restore{m_NotifyingTypedValue, m_NotifyingTypedValue};
        m_NotifyingTypedValue = true;
        this->NotifyValueChanging();
    }

    // Write the editor's text without echoing value-change callbacks back
    // into the typed field — the idiom for programmatic text sync.
    void SetTextSuppressed(const std::string& s)
    {
        if (!m_Text)
            return;
        m_SuppressCallbacks = true;
        WriteEditorText(s);
        m_SuppressCallbacks = false;
    }

    // Every write of the editor's text from this field goes here, so the placeholder follows it.
    void WriteEditorText(const std::string& text)
    {
        if (!m_Text)
            return;
        m_Text->SetValue(text);
        SyncPlaceholderVisibility();
    }

    // The hint shows only while the field holds no text; the mixed state's dash is text too.
    void SyncPlaceholderVisibility()
    {
        if (!m_Placeholder)
            return;
        const bool shown = !m_Placeholder->GetText().empty() && m_Text && m_Text->GetValue().empty();
        if (shown)
            m_Placeholder->RemoveClass("hidden");
        else
            m_Placeholder->AddClass("hidden");
    }

    void InitializeTextInput()
    {
        auto text = std::make_unique<TextInput>();
        m_Text = text.get();
        // Internal editor: focus is owned by the outer field. This keeps
        // tab order and UIManager::m_FocusId expressed in terms of the
        // field rather than the TextInput itself.
        if (m_Text)
        {
            m_Text->SetFocusProxy(this);
            // Generic class so a field with a suffix can lay the editor out next to
            // the suffix label (see .has-suffix > .field-editor in core.css).
            m_Text->AddClass("field-editor");
            /* The control root is the focus-within host: a numeric field keeps
               its accent while the drag grip owns the pointer and the inner
               editor is not itself focused. One class here means styling can
               say that in a single selector. */
            this->AddClass("field-editor-host");
        }
        this->AddChild(std::move(text));

        if (m_Text)
        {
            // Live editing notifications are mapped to ValueChanging on the
            // typed field, while the commit callback performs a final resolve
            // and fires ValueChanged.
            m_Text->SetOnValueChanging([this](const std::string&)
                                       { OnTextEditingChanged(); });
            m_Text->SetOnValueChanged([this](const std::string&)
                                      { OnTextEditingChanged(); });
            m_Text->SetOnCommit([this](TextInput::EditEnd end)
                                { OnTextCommit(end); });
        }
    }

    void OnTextEditingChanged()
    {
        if (m_SuppressCallbacks || !m_Text)
            return;

        m_Mixed = false;  // a real user edit replaces the indeterminate state
        HideCaptionWhileEditing(true);

        std::string raw = m_Text->GetValue();
        std::string filtered = m_Filter ? m_Filter(raw, false) : raw;

        if (filtered != raw)
            SetTextSuppressed(filtered);
        else
            SyncPlaceholderVisibility();

        T newValue = this->m_Value;
        bool hasNewValue = false;

        if (!filtered.empty())
        {
            if (m_Parse)
            {
                T parsed{};
                if (m_Parse(filtered, parsed, false))
                {
                    newValue = ConstrainTypedValue(parsed);
                    hasNewValue = true;
                }
            }
        }
        else
        {
            newValue = ConstrainTypedValue(m_EmptyPreview);
            hasNewValue = true;
        }

        if (hasNewValue && newValue != this->m_Value)
        {
            this->m_Value = newValue;
            this->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
            NotifyTypedValueChanging();
        }
    }

    void OnTextCommit(TextInput::EditEnd end)
    {
        if (m_SuppressCallbacks || !m_Text)
            return;

        // Escape restores the editor's text before it calls here.
        SyncPlaceholderVisibility();

        // Finalized while still showing the mixed placeholder (focused + blurred
        // without typing): keep it indeterminate, don't commit the placeholder.
        if (m_Mixed)
            return;

        // An edit ends at its start on an Escape that the cancel callback takes, or when it started mixed and ends on
        // the dash. Any other Escape commits the restored text below.
        const bool cancelTaken = end == TextInput::EditEnd::Cancel && m_OnCancel;
        const bool endsOnTheDash = m_EditStartedMixed && m_OnCommit && m_Text->GetValue() == kMixedText;
        if (cancelTaken || endsOnTheDash)
        {
            ReturnToEditStart();
            return;
        }

        std::string raw = m_Text->GetValue();
        std::string filtered = m_Filter ? m_Filter(raw, true) : raw;

        // Typing previews each partial text that parses (OnTextEditingChanged); a refused final text
        // restores the value the edit started from, not the last partial text.
        T resolved = m_HasEditStartValue ? m_EditStartValue : this->m_Value;
        bool hasResolved = false;

        if (!filtered.empty())
        {
            if (m_Parse)
            {
                T parsed{};
                if (m_Parse(filtered, parsed, true))
                {
                    resolved = ConstrainTypedValue(parsed);
                    hasResolved = true;
                }
            }
        }
        else
        {
            resolved = ConstrainTypedValue(m_EmptyCommit);
            hasResolved = true;
        }

        // A refused text commits no value: an edit that started mixed ends at its start, as Escape does.
        if (!hasResolved && m_EditStartedMixed)
        {
            ReturnToEditStart();
            return;
        }

        m_SuppressCallbacks = true;
        this->m_Value = resolved;
        m_EditStartValue = resolved;
        m_EditStartedMixed = false;
        if (m_Text)
        {
            std::string display;
            if (m_Format)
                display = m_Format(this->m_Value);
            else
                display = filtered;

            if (m_Text->GetValue() != display)
                WriteEditorText(display);
        }
        m_SuppressCallbacks = false;
        if (m_CaptionHiddenWhileEditing && !(resolved == m_ValueCaptionDescribes))
            m_CaptionAwaitsNewText = true;
        else
            HideCaptionWhileEditing(false);

        this->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
        this->NotifyValueChanged();
        if (m_OnCommit)
            m_OnCommit();
    }

    // Ends an edit at the value and the mixed state that it started from; the commit callback does not run. The
    // cancel callback lets the host put back each object's own value; without it, ValueChanged closes the preview.
    void ReturnToEditStart()
    {
        this->m_Value = m_EditStartValue;
        if (m_EditStartedMixed)
            SetMixed();
        HideCaptionWhileEditing(false);
        this->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
        if (m_OnCancel)
        {
            m_OnCancel();
            return;
        }
        this->NotifyValueChanged();
    }
};

// Non-templated string field built on top of TextFieldBase<std::string>.
// This represents a simple text value field backed by a TextInput editor.
class TextField : public TextFieldBase<std::string>
{
  public:
    using ValueType = std::string;

    TextField()
    {
        // For string fields the text is the value: identity filter/parse/format.
        SetFilterFunction([](const std::string& raw, bool /*isFinal*/)
                          { return raw; });

        SetParseFunction([](const std::string& text, std::string& out, bool /*isFinal*/)
                         {
	        out = text;
	        return true; });

        SetFormatFunction([](const std::string& v)
                          { return v; });

        SetEmptyValues(std::string{}, std::string{});
        SetValue(std::string{});

        // Free text — a name box, a search field. Clicking one means "put the
        // caret here", not "replace everything", so mouse focus leaves the
        // click's caret alone. An inspector field that wants the numeric-field
        // behaviour calls SetSelectsAllOnMouseFocus(true).
        SetSelectsAllOnMouseFocus(false);
    }

    /** Draws the value as bullets (TextInput::SetMasked); the `masked` attribute in a layout. */
    void SetMasked(bool masked)
    {
        if (TextInput* input = GetTextInput())
            input->SetMasked(masked);
    }
    bool IsMasked() const
    {
        const TextInput* input = GetTextInput();
        return input && input->IsMasked();
    }
};

} // namespace GameEngine
