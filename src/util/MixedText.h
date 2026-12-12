#pragma once

#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <Utf8.h>

#include <cstdint>
#include <string>

// Mixed-script text helpers shared by flashcards and the dictionary
// browser: Latin runs render in a normal UI font while CJK runs use the
// card/dictionary font (which may be a handwritten SD font). Widths and
// drawing group consecutive codepoints by script so kerning inside a run
// is preserved.

namespace mixedtext {

inline bool isCjkCodepoint(const uint32_t cp) {
  return (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0x3400 && cp <= 0x9FFF) ||
         (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF66 && cp <= 0xFF9D) || (cp >= 0x20000 && cp <= 0x2FA1F);
}

inline void appendCodepoint(std::string& out, const uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

template <typename RunFn>
inline void forEachRun(const std::string& text, const int cjkFontId, RunFn&& fn) {
  std::string run;
  bool runIsCjk = false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text.c_str());
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    const bool cjk = cjkFontId != 0 && isCjkCodepoint(cp);
    if (!run.empty() && cjk != runIsCjk) {
      fn(run, runIsCjk);
      run.clear();
    }
    runIsCjk = cjk;
    appendCodepoint(run, cp);
  }
  if (!run.empty()) fn(run, runIsCjk);
}

inline int textWidth(GfxRenderer& renderer, const std::string& text, const int latinFontId, const int cjkFontId) {
  int width = 0;
  forEachRun(text, cjkFontId, [&](const std::string& run, const bool isCjk) {
    width += renderer.getTextWidth(isCjk ? cjkFontId : latinFontId, run.c_str());
  });
  return width;
}

inline void drawText(GfxRenderer& renderer, const int x, const int y, const std::string& text, const int latinFontId,
                     const int cjkFontId, const bool black, const EpdFontFamily::Style style) {
  int cursorX = x;
  forEachRun(text, cjkFontId, [&](const std::string& run, const bool isCjk) {
    const int fontId = isCjk ? cjkFontId : latinFontId;
    renderer.drawText(fontId, cursorX, y, run.c_str(), black, style);
    cursorX += renderer.getTextWidth(fontId, run.c_str(), style);
  });
}

inline std::string truncate(GfxRenderer& renderer, const std::string& text, const int maxWidth, const int latinFontId,
                            const int cjkFontId) {
  if (textWidth(renderer, text, latinFontId, cjkFontId) <= maxWidth) return text;
  const std::string ellipsis = "…";
  const int ellipsisW = textWidth(renderer, ellipsis, latinFontId, cjkFontId);
  std::string out;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text.c_str());
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    std::string ch;
    appendCodepoint(ch, cp);
    if (textWidth(renderer, out + ch, latinFontId, cjkFontId) + ellipsisW > maxWidth) break;
    out += ch;
  }
  return out + ellipsis;
}

}  // namespace mixedtext
