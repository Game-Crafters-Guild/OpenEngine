#pragma once

// The text that ConsoleSinkProbe logs and that ConsoleSinkTests expects: Latin, Cyrillic and CJK letters, which no
// single console code page holds together. The two literals hold the same letters.
inline constexpr char kConsoleSinkProbeText[] = "Grüße Привет 日本語";
inline constexpr wchar_t kConsoleSinkProbeWideText[] = L"Grüße Привет 日本語";

// ConsoleSinkProbe also logs one line of "-" and then this letter, kConsoleSinkProbeLongLineLetters times. Each letter
// takes two bytes in UTF-8 and one UTF-16 unit. With its color sequence and reset, the line takes 2,218 bytes and
// 1,118 units: more than the sink's buffer of 1,024 units, so the sink writes the line in two parts.
inline constexpr char kConsoleSinkProbeLongLineLetter[] = "Ж";
inline constexpr wchar_t kConsoleSinkProbeLongLineWideLetter = L'Ж';
inline constexpr int kConsoleSinkProbeLongLineLetters = 1100;

// The first argument of ConsoleSinkProbe for the redirect case, followed by the file for standard output and the
// file for standard error.
inline constexpr wchar_t kConsoleSinkProbeRedirectFlag[] = L"--redirect";
// Split-stream cases: redirect only stderr or only stdout to a file, then write the remaining console's screen rows.
inline constexpr wchar_t kConsoleSinkProbeRedirectStderrFlag[] = L"--redirect-stderr";
inline constexpr wchar_t kConsoleSinkProbeRedirectStdoutFlag[] = L"--redirect-stdout";
// Dynamic SetConfig color toggle case: starts with colors off, enables them, then disables them, and writes screen rows.
inline constexpr wchar_t kConsoleSinkProbeToggleColorsFlag[] = L"--toggle-colors";

// The exit code of ConsoleSinkProbe when it must read a console and its standard output is not one.
inline constexpr int kConsoleSinkProbeNoConsole = 3;
// The exit code of ConsoleSinkProbe when it cannot write the file of the screen rows.
inline constexpr int kConsoleSinkProbeNoScreenFile = 4;
// The exit code of ConsoleSinkProbe when it cannot point a standard stream at a file.
inline constexpr int kConsoleSinkProbeNoRedirect = 5;
