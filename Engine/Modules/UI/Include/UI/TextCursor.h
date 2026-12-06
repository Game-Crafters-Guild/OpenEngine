#pragma once

namespace GameEngine::UI
{

/// A caret and the selection it drags, in byte offsets into the UTF-8 text it indexes. Every
/// control that selects text keeps its selection in this type: a text area keeps one per cursor,
/// a run of labels (TextRunSelection) keeps one over the run's joined text.
struct TextCursor
{
    /// Where the caret is.
    int Caret = 0;
    /// Where the selection started; -1 when there is no selection.
    int Anchor = -1;
    /// The x, in px from the line start, that vertical movement keeps; -1 when none is kept.
    float PreferredX = -1.0f;

    /// True when the anchor is set and differs from the caret.
    bool HasSelection() const { return Anchor >= 0 && Anchor != Caret; }
    /// The first selected byte; the caret when there is no selection.
    int SelectionStart() const { return HasSelection() ? (Caret < Anchor ? Caret : Anchor) : Caret; }
    /// One past the last selected byte; the caret when there is no selection.
    int SelectionEnd() const { return HasSelection() ? (Caret > Anchor ? Caret : Anchor) : Caret; }

    /// Moves the caret to `caret`. With `extend` the selection grows from where it started (from
    /// the old caret when there was none); without, the selection goes.
    void MoveTo(int caret, bool extend)
    {
        if (extend && Anchor < 0)
            Anchor = Caret;
        if (!extend)
            Anchor = -1;
        Caret = caret;
    }
};

} // namespace GameEngine::UI
