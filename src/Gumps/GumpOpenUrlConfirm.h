// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// shard-initiated url confirm: packet 0xA5 never opens anything on its own,
// this gump asks the player and auto-ignores after the timeout

#ifndef GumpOpenUrlConfirmH
#define GumpOpenUrlConfirmH

#include "Gump.h"

class CGumpOpenUrlConfirm : public CGump
{
    astr_t Url;
    uint64_t Expires = 0;

private:
    static const int ID_OUC_BUTTON_OK = 1;
    static const int ID_OUC_BUTTON_IGNORE = 2;

    void Ignore();

public:
    static const uint64_t TIMEOUT_MS = 60000;

    CGumpOpenUrlConfirm(const astr_t &url);
    virtual ~CGumpOpenUrlConfirm() override;

    GUMP_BUTTON_EVENT_H override;
    virtual void PrepareContent() override;
};

#endif // GumpOpenUrlConfirmH
