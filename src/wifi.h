// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QStringList>

#include <optional>

// Kernel side of Wi-Fi and display: wake-on-WLAN configuration (nl80211), radio switch (rfkill), display state
// (DRM connectors).
class WifiRadio
{
public:
    enum class Wowlan { Unknown, Off, On };

    WifiRadio();

    // Wake-on-WLAN triggers configured on the wiphy of the interface. Off: cfg80211 disconnects the interface when
    // the system suspends (also when the hardware has no wake-on-WLAN at all).
    static Wowlan wowlan(const QString &interface);

    // true if any connected display is on, false if all are off, nullopt without connected DRM connectors
    static std::optional<bool> displayOn();

    // Soft-blocks the radios of the wiphys of the interfaces (rfkill). Remembered in a state file until unblock(),
    // so that a restart of the service unblocks them again.
    bool block(const QStringList &interfaces);
    // Removes the soft blocks set by block() that are still in place.
    void unblock();
    bool blocked() const { return !m_blocked.isEmpty(); }

private:
    bool writeEvent(uint index, bool soft);
    void saveState();

    // rfkill names (phyN) blocked by us
    QStringList m_blocked;
};
