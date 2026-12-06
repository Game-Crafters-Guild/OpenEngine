#pragma once

// The Transform inspector: its registration, and the clipboard text of its rows (the Copy text and the Paste
// parse). TransformInspector.cpp defines them; the built-in registration and EditorTests call them.

#include <string>

namespace GameEngine
{

namespace Mathematics
{
struct Vector3;
struct WorldPosition;
}

// Registers the default Transform component inspector with InspectorRegistry.
void RegisterTransformInspector();

// The text a Transform rotation or scale row's Copy puts on the clipboard: X, Y and Z with six significant digits,
// joined by ", ".
std::string TransformRowClipboardText(const Mathematics::Vector3& value);

// The text a Transform position row's Copy puts on the clipboard: for each axis the shortest text that parses back
// to the same double, joined by ", ".
std::string TransformRowClipboardText(const Mathematics::WorldPosition& value);

// The row's Paste reads exactly three finite numbers in double. A tab, a newline or a semicolon separates them when the
// text holds one, otherwise a comma, otherwise a space. A number takes only the fields' thousands spaces, and never a
// comma. Returns false and keeps `out` on any other text.
bool TryParseTransformRowClipboardText(const std::string& text, Mathematics::WorldPosition& out);

// The Paste of a rotation or scale row: the position row's text, also refused when a number is past a float's largest
// finite value. Returns false and keeps `out` on a refusal.
bool TryParseTransformRowClipboardText(const std::string& text, Mathematics::Vector3& out);

// The text of the section's Copy All Transform Values: the Position, Rotation, Scale and World Position rows, one line
// each, in the row Copy form.
std::string TransformClipboardText(const Mathematics::WorldPosition& localPosition, const Mathematics::Vector3& rotationDegrees,
                                   const Mathematics::Vector3& scale, const Mathematics::WorldPosition& worldPosition);

// Paste All Transform Values reads the Copy All lines (the World Position line is checked, not applied), or exactly nine
// numbers in the row Paste form: the position in double, then the rotation in degrees and the scale. Returns false and
// keeps the outputs on any other text.
bool TryParseTransformClipboardText(const std::string& text, Mathematics::WorldPosition& outPosition,
                                    Mathematics::Vector3& outRotationDegrees, Mathematics::Vector3& outScale);

} // namespace GameEngine
