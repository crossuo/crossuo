// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

#include <cstdint>

#include "GumpOpenUrlConfirm.h"
#include "../Globals.h"
#include "../GameWindow.h"
#include "../CrossUO.h"
#include "../Managers/GumpManager.h"
#include "../GUI/GUIResizepic.h"
#include "../GUI/GUIButton.h"
#include "../GUI/GUIText.h"

const short OUC_WIDTH = 500;
const short OUC_HEIGHT = 185;

CGumpOpenUrlConfirm::CGumpOpenUrlConfirm(const astr_t &url)
    : CGump(GT_OPEN_URL_CONFIRM, 0, (g_GameWindow.GetSize().Width - OUC_WIDTH) / 2, 150)
    , Url(url)
    , Expires(g_Ticks + TIMEOUT_MS)
{
    const short width = OUC_WIDTH;
    const short height = OUC_HEIGHT;

    // same chrome as the logout/notification dialog (CGumpNotify)
    Add(new CGUIResizepic(0, 0x0A28, 0, 0, width, height));

    CGUIText *label = (CGUIText *)Add(new CGUIText(0x0386, 40, 40));
    label->CreateTextureA(1, "Shard is asking to open a web page:", width - 40);

    CGUIText *urlText = (CGUIText *)Add(new CGUIText(0x0386, 40, 80));
    urlText->CreateTextureA(1, Url, width - 40);

    // check = open, cross = ignore (the same buttons CGumpQuestion uses)
    const short buttonY = height - 50;
    Add(new CGUIButton(ID_OUC_BUTTON_OK, 0x081A, 0x081C, 0x081B, 200, buttonY));
    Add(new CGUIButton(ID_OUC_BUTTON_IGNORE, 0x0817, 0x0819, 0x0818, 260, buttonY));
}

CGumpOpenUrlConfirm::~CGumpOpenUrlConfirm() = default;

void CGumpOpenUrlConfirm::Ignore()
{
    Warning(Client, "Ignored shard url request: %s", Url.c_str());
    RemoveMark = true;
}

void CGumpOpenUrlConfirm::GUMP_BUTTON_EVENT_C
{
    if (serial == ID_OUC_BUTTON_OK)
    {
        Info(Client, "Accepted shard url request: %s", Url.c_str());
        RemoveMark = true;
        g_Game.GoToWebLink(Url);
    }
    else if (serial == ID_OUC_BUTTON_IGNORE)
    {
        Ignore();
    }
}

void CGumpOpenUrlConfirm::PrepareContent()
{
    // the confirm stays above every other gump: the queue tail is drawn
    // last, and any other gump that gets clicked is moved there, so re-pin
    // each frame until the dialog is answered or times out
    g_GumpManager.MoveToBack(this);

    if (g_Ticks >= Expires)
    {
        Ignore();
    }
}
