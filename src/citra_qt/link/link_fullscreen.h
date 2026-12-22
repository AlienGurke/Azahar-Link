// Full screen without G-Sync / FreeSync (Windows), as in mGBA-Link. The same file in melonDS-Link
// and Azahar-Link. GPL-3.0-or-later.
#pragma once

class QWidget;

namespace Link
{
namespace Fullscreen
{
// after showFullScreen(): a black border of one pixel around the picture. With it Windows keeps
// composing the desktop - without it the window goes straight to the screen, G-Sync / FreeSync
// takes over at the game's 60 Hz, and an OLED then shows brighter colors with more contrast.
void KeepComposed(QWidget* window);
// before leaving full screen (does nothing if there is no such border)
void Leave(QWidget* window);
}
}
