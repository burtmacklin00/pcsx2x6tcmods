// SPDX-FileCopyrightText: 2026 PCSX2x6 TC mods (NF)
// SPDX-License-Identifier: GPL-3.0+
//
// ADMtek AN986 "Pegasus" USB 1.1 Ethernet adapter, as used by Time Crisis 4's
// twin-cabinet link. The game's own AN986/INET drivers run unchanged; the
// adapter's Ethernet frames go to the other emulator copy over localhost UDP,
// like a crossover cable between the two cabinets.
//
// Settings: [USB2] Type = an986. Cabinet side comes from TC_LINK_ROLE
// (left | right); UDP ports are TC_LINK_PORT+10 (left) and +11 (right).

#pragma once

#include "USB/deviceproxy.h"

namespace usb_an986
{
	class AN986Device final : public DeviceProxy
	{
	public:
		USBDevice* CreateDevice(SettingsInterface& si, u32 port, u32 subtype) const override;
		const char* Name() const override;
		const char* TypeName() const override;
		const char* IconName() const override;
		bool Freeze(USBDevice* dev, StateWrapper& sw) const override;
	};
} // namespace usb_an986
