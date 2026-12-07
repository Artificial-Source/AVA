#include "sys.h"
#include "Key.h"
#include "debug.h"

namespace ava::tui::terminal {

Key character_key(wchar_t wch)
{
  if (wch == L'\r')
    return Key::Enter;
  if (wch == L'\n')
    return Key::ShiftEnter;
  if (wch == L'\t')
    return Key::Tab;
  if (wch == L' ')
    return Key::Space;
  if (wch == 0x00)
    return Key::CtrlSpace;
  if (wch == 0x1B)
    return Key::Escape;
  if (wch == 0x01)
    return Key::CtrlA;
  if (wch == 0x02)
    return Key::CtrlB;
  if (wch == 0x03)
    return Key::CtrlC;
  if (wch == 0x04)
    return Key::CtrlD;
  if (wch == 0x05)
    return Key::CtrlE;
  if (wch == 0x06)
    return Key::CtrlF;
  if (wch == 0x07)
    return Key::CtrlG;
  if (wch == 0x08)
    return Key::CtrlH;
  if (wch == 0x0B)
    return Key::CtrlK;
  if (wch == 0x0C)
    return Key::CtrlL;
  if (wch == 0x1F)
    return Key::CtrlMinus;
  if (wch == 0x0E)
    return Key::CtrlN;
  if (wch == 0x0F)
    return Key::CtrlO;
  if (wch == 0x10)
    return Key::CtrlP;
  if (wch == 0x11)
    return Key::CtrlQ;
  if (wch == 0x12)
    return Key::CtrlR;
  if (wch == 0x13)
    return Key::CtrlS;
  if (wch == 0x14)
    return Key::CtrlT;
  if (wch == 0x15)
    return Key::CtrlU;
  if (wch == 0x16)
    return Key::CtrlV;
  if (wch == 0x17)
    return Key::CtrlW;
  if (wch == 0x18)
    return Key::CtrlX;
  if (wch == 0x19)
    return Key::CtrlY;
  if (wch == 0x1A)
    return Key::CtrlZ;
  if (wch == 0x1C)
    return Key::Unknown;                // Not handled.
  if (wch == 0x1D)
    return Key::CtrlRightBracket;
  if (wch == 0x1E)
    return Key::Unknown;                // Not handled.
  if (wch == 0x7F)
    return Key::Backspace;
  // Paranoia check: all control characters should be handled.
  ASSERT(wch >= 0x20);
  return Key::WideCharacter;
}

} // namespace ava::tui::terminal
