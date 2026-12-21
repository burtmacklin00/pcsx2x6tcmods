// SPDX-FileCopyrightText: 2026 PCSX2x6 TC mods (NF)
// SPDX-License-Identifier: GPL-3.0+
//
// ADMtek AN986 "Pegasus" USB Ethernet adapter (see usb-an986.h).
// Register / request layout follows the public ADMtek Pegasus documentation
// (the same layout the Linux "pegasus" driver uses).

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "Host.h"
#include "IconsFontAwesome.h"
#include "StateWrapper.h"
#include "USB/USB.h"
#include "USB/qemu-usb/USBinternal.h"
#include "USB/qemu-usb/desc.h"
#include "USB/qemu-usb/qusb.h"
#include "USB/usb-an986/usb-an986.h"

#include "common/Console.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
using an_socket_t = SOCKET;
static constexpr an_socket_t AN_BAD_SOCKET = INVALID_SOCKET;
#define an_close_socket closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using an_socket_t = int;
static constexpr an_socket_t AN_BAD_SOCKET = -1;
#define an_close_socket close
#endif

#include "CabinetLink.h"

static USBDevice* s_an986_dev = nullptr;
static bool s_an986_vendor_seen = false;
static bool s_an986_active = false; // the game's driver has loaded
static std::atomic<bool> s_an986_traffic{false};
// Log the game's link status byte (first payload byte of its UDP packets) whenever it changes.
static void AN986LogStatus(const char* dir, const u8* f, size_t len, int& last, int& logged)
{
	if (len < 44 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 0x11)
		return;
	const int v = f[42];
	if (v == last || logged >= 400)
		return;
	last = v;
	logged++;
	Console.WriteLn("[TC4 Link] %s status -> %02x", dir, v);
}
static int s_an986_tx_stat = -1, s_an986_rx_stat = -1, s_an986_tx_logged = 0, s_an986_rx_logged = 0;
static int s_an986_wait = 0;       // frames since then
static int s_an986_replugs = 0;

namespace usb_an986
{
	// ------------------------------------------------------------------
	// Descriptors: VID 0B9A PID 0500, the namco adapter TC4's an986.irx 1.80 accepts
	// (its other entry is ADMtek 07A6:8513 PegasusIII)
	// EP1 bulk IN (rx frames), EP2 bulk OUT (tx frames), EP3 interrupt IN (status)
	// ------------------------------------------------------------------
	static const uint8_t dev_descriptor[] = {
		0x12, 0x01, 0x10, 0x01, // bLength, DEVICE, bcdUSB 1.10
		0x00, 0x00, 0x00, 0x08, // class/sub/proto vendor-specific, ep0 max 8
		0x9A, 0x0B, 0x00, 0x05, // idVendor 0x0B9A (namco), idProduct 0x0500 ("System246 UE PCB" in TC4's an986.irx)
		0x01, 0x01, 0x01, 0x02, // bcdDevice 1.01, iManufacturer, iProduct
		0x03, 0x01,             // iSerialNumber, bNumConfigurations
	};
	static const uint8_t config_descriptor[] = {
		0x09, 0x02, 0x27, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32, // config, 39 bytes, 100mA
		0x09, 0x04, 0x00, 0x00, 0x03, 0xFF, 0x00, 0xFF, 0x00, // interface, 3 endpoints, vendor class
		0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,             // EP1 IN bulk 64
		0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,             // EP2 OUT bulk 64
		0x07, 0x05, 0x83, 0x03, 0x08, 0x00, 0x01,             // EP3 IN interrupt 8, 1ms
	};
	static const USBDescStrings strings = {"", "namco", "System246 UE PCB", "0001"};

	// Pegasus registers / requests
	enum : u8
	{
		REQ_GET_REGS = 0xF0,
		REQ_SET_REGS = 0xF1,
		REG_ETH_CTRL0 = 0x00,
		REG_ETH_ID = 0x10,
		REG_EPROM_OFFSET = 0x20,
		REG_EPROM_DATA = 0x21,
		REG_EPROM_CTRL = 0x23,
		REG_PHY_ADDR = 0x25,
		REG_PHY_DATA = 0x26,
		REG_PHY_CTRL = 0x28,
		EPROM_WRITE = 0x01,
		EPROM_READ = 0x02,
		EPROM_DONE = 0x04,
		PHY_DONE = 0x80,
		PHY_READ = 0x40,
		PHY_WRITE = 0x20,
	};

	static constexpr size_t MAX_FRAME = 1536;

	// ------------------------------------------------------------------
	// Localhost UDP "cable" between the two emulator copies
	// ------------------------------------------------------------------
	class Cable
	{
	public:
		bool Open(u16 local_port, u16 peer_port)
		{
#ifdef _WIN32
			WSADATA wsa;
			if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
				return false;
#endif
			m_socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (m_socket == AN_BAD_SOCKET)
				return false;
			sockaddr_in local{};
			local.sin_family = AF_INET;
			local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			local.sin_port = htons(local_port);
			if (::bind(m_socket, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
			{
				an_close_socket(m_socket);
				m_socket = AN_BAD_SOCKET;
				return false;
			}
#ifdef _WIN32
			DWORD timeout = 100;
			setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
			timeval timeout{0, 100000};
			setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
			m_peer.sin_family = AF_INET;
			m_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			m_peer.sin_port = htons(peer_port);
			m_running = true;
			m_thread = std::thread([this]() { ThreadMain(); });
			return true;
		}

		void Close()
		{
			if (m_socket == AN_BAD_SOCKET)
				return;
			m_running = false;
			if (m_thread.joinable())
				m_thread.join();
			an_close_socket(m_socket);
			m_socket = AN_BAD_SOCKET;
		}

		~Cable() { Close(); }

		void Send(const u8* data, size_t size)
		{
			if (m_socket == AN_BAD_SOCKET)
				return;
			::sendto(m_socket, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
				reinterpret_cast<const sockaddr*>(&m_peer), sizeof(m_peer));
		}

		bool Pop(std::vector<u8>& out)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_queue.empty())
				return false;
			out = std::move(m_queue.front());
			m_queue.pop_front();
			return true;
		}

		u64 received = 0;

	private:
		void ThreadMain()
		{
			std::array<u8, 2048> buf;
			while (m_running)
			{
				sockaddr_in from{};
#ifdef _WIN32
				int from_len = sizeof(from);
#else
				socklen_t from_len = sizeof(from);
#endif
				const auto got = ::recvfrom(m_socket, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
					reinterpret_cast<sockaddr*>(&from), &from_len);
				if (got <= 0)
					continue; // timeout, or Windows ICMP "port unreachable" before the peer starts
				if (from.sin_port != m_peer.sin_port || from.sin_addr.s_addr != m_peer.sin_addr.s_addr)
					continue;
				if (got < 14 || static_cast<size_t>(got) > MAX_FRAME)
					continue;
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_queue.size() < 128)
					m_queue.emplace_back(buf.data(), buf.data() + got);
				received++;
			}
		}

		an_socket_t m_socket = AN_BAD_SOCKET;
		sockaddr_in m_peer{};
		std::thread m_thread;
		std::atomic<bool> m_running{false};
		std::mutex m_mutex;
		std::deque<std::vector<u8>> m_queue;
	};

	// ------------------------------------------------------------------
	// Device state
	// ------------------------------------------------------------------
	struct AN986State
	{
		USBDevice dev{};
		USBDesc desc{};
		USBDescDevice desc_dev{};

		std::array<u8, 256> regs{};
		std::array<u16, 64> eeprom{};
		std::array<u16, 32> phy{};
		std::array<u8, 6> mac{};
		std::vector<u8> tx; // bulk OUT frame being assembled (2-byte length + frame)
		std::vector<u8> rx; // frame currently being returned on bulk IN
		size_t rx_pos = 0;
		u64 tx_count = 0, rx_count = 0;
		Cable cable;
		bool cable_ok = false;
	};

	static u32 crc32_eth(const u8* data, size_t len)
	{
		u32 crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < len; i++)
		{
			crc ^= data[i];
			for (int k = 0; k < 8; k++)
				crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
		return ~crc;
	}

	static void reset_regs(AN986State* s)
	{
		s->regs.fill(0);
		for (int i = 0; i < 6; i++)
			s->regs[REG_ETH_ID + i] = s->mac[i];
		s->regs[REG_EPROM_CTRL] = EPROM_DONE;
		s->regs[REG_PHY_CTRL] = PHY_DONE;
		// PHY: link up, 100 Mbit full duplex, autonegotiation complete
		s->phy.fill(0);
		s->phy[0] = 0x3100;         // BMCR: 100M, autoneg enabled, full duplex
		s->phy[1] = 0x782D;         // BMSR: 100FD/100HD/10FD/10HD capable, autoneg done, LINK UP
		s->phy[2] = 0x0022;         // PHY id 1
		s->phy[3] = 0x5610;         // PHY id 2
		s->phy[4] = 0x05E1;         // ANAR
		s->phy[5] = 0x45E1;         // ANLPAR: partner 100FD
		s->tx.clear();
		s->rx.clear();
		s->rx_pos = 0;
	}

	static void handle_reset(USBDevice* dev)
	{
		AN986State* s = USB_CONTAINER_OF(dev, AN986State, dev);
		reset_regs(s);
	}

	static void write_reg(AN986State* s, u8 reg, u8 value)
	{
		if (reg == 0x01)
			value &= ~0x08; // EthCtrl1 reset bit: the driver waits for it to clear
		s->regs[reg] = value;
		if (reg == REG_EPROM_CTRL)
		{
			const u8 word = s->regs[REG_EPROM_OFFSET] & 0x3F;
			if (value & EPROM_READ)
			{
				s->regs[REG_EPROM_DATA] = static_cast<u8>(s->eeprom[word]);
				s->regs[REG_EPROM_DATA + 1] = static_cast<u8>(s->eeprom[word] >> 8);
			}
			else if (value & EPROM_WRITE)
			{
				s->eeprom[word] = static_cast<u16>(s->regs[REG_EPROM_DATA] | (s->regs[REG_EPROM_DATA + 1] << 8));
			}
			s->regs[REG_EPROM_CTRL] = static_cast<u8>((value & ~(EPROM_READ | EPROM_WRITE)) | EPROM_DONE);
		}
		else if (reg == REG_PHY_CTRL)
		{
			const u8 index = value & 0x1F;
			if (value & PHY_READ)
			{
				s->regs[REG_PHY_DATA] = static_cast<u8>(s->phy[index]);
				s->regs[REG_PHY_DATA + 1] = static_cast<u8>(s->phy[index] >> 8);
			}
			else if (value & PHY_WRITE)
			{
				u16 v = static_cast<u16>(s->regs[REG_PHY_DATA] | (s->regs[REG_PHY_DATA + 1] << 8));
				if (index == 0)
					v &= ~0x8200; // reset / restart-autoneg bits self-clear
				if (index != 1) // BMSR is read only
					s->phy[index] = v;
			}
			s->regs[REG_PHY_CTRL] = static_cast<u8>((value & 0x1F) | PHY_DONE);
		}
	}

	static void handle_control(USBDevice* dev, USBPacket* p, int request, int value, int index, int length, uint8_t* data)
	{
		AN986State* s = USB_CONTAINER_OF(dev, AN986State, dev);
		static int setup_logged = 0;
		if (setup_logged < 24 && (request & 0x6000) == 0)
		{
			setup_logged++;
			Console.WriteLn("[TC4 Link] adapter setup %04x val %04x len %d", request, value, length);
		}
		if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0)
			return;
		s_an986_vendor_seen = true;

		const u8 reg = static_cast<u8>(index);
		static int logged = 0;
		if (logged < 24)
		{
			logged++;
			Console.WriteLn("[TC4 Link] adapter request %04x reg %02x len %d", request, reg, length);
		}
		switch (request)
		{
			case VendorDeviceRequest | REQ_GET_REGS:
			{
				const int n = std::min(length, 256 - reg);
				for (int i = 0; i < n; i++)
					data[i] = s->regs[reg + i];
				p->actual_length = n;
				return;
			}
			case VendorDeviceOutRequest | REQ_SET_REGS:
			{
				if (length <= 1)
				{
					// single register write: value carries the data
					write_reg(s, reg, static_cast<u8>(length == 1 ? data[0] : value));
				}
				else
				{
					const int n = std::min(length, 256 - reg);
					// write data registers first, control registers last
					for (int i = 0; i < n; i++)
						s->regs[reg + i] = data[i];
					for (int i = 0; i < n; i++)
					{
						const u8 r = static_cast<u8>(reg + i);
						if (r == 0x01 || r == REG_EPROM_CTRL || r == REG_PHY_CTRL)
							write_reg(s, r, data[i]);
					}
				}
				p->actual_length = 0;
				return;
			}
			default:
				p->status = USB_RET_STALL;
				return;
		}
	}

	static void handle_data(USBDevice* dev, USBPacket* p)
	{
		AN986State* s = USB_CONTAINER_OF(dev, AN986State, dev);
		const u8 ep = p->ep->nr;

		if (p->pid == USB_TOKEN_OUT && ep == 2)
		{
			// TX: [len lo][len hi][frame ...]
			const size_t size = usb_packet_size(p);
			const size_t old = s->tx.size();
			s->tx.resize(old + size);
			usb_packet_copy(p, s->tx.data() + old, size);
			if (s->tx.size() >= 2)
			{
				const size_t len = (s->tx[0] | (s->tx[1] << 8)) & 0x7FF;
				const bool short_packet = (size % 64) != 0 || size == 0;
				if (s->tx.size() >= len + 2 || short_packet || s->tx.size() > MAX_FRAME + 64)
				{
					const size_t frame = std::min(len, s->tx.size() - 2);
					if (frame >= 14 && s->cable_ok)
					{
						s->cable.Send(s->tx.data() + 2, frame);
						s_an986_traffic.store(true, std::memory_order_relaxed);
						AN986LogStatus("TX", s->tx.data() + 2, frame, s_an986_tx_stat, s_an986_tx_logged);
						if (++s->tx_count <= 4 || s->tx_count % 3600 == 0)
							Console.WriteLn("[TC4 Link] TX frame #%llu (%zu bytes)", static_cast<unsigned long long>(s->tx_count), frame);
						if (s->tx_count <= 12 || (s->tx_count % 600) == 0)
						{
							// first bytes of the frame: shows which address each cabinet uses
							char hex[3 * 44 + 1] = {};
							const size_t n = std::min<size_t>(frame, 44);
							for (size_t i = 0; i < n; i++)
								std::snprintf(hex + i * 3, 4, "%02x ", s->tx[2 + i]);
							Console.WriteLn("[TC4 Link] TX #%llu: %s", static_cast<unsigned long long>(s->tx_count), hex);
						}
					}
					s->tx.clear();
				}
			}
			return;
		}

		if (p->pid == USB_TOKEN_IN && ep == 1)
		{
			// RX, as TC4's an986.irx parses it (PegasusII/III style):
			// [LE16 total = frame + 8][frame, at least 60 bytes][CRC32 x4][status 0 = ok][0]
			if (s->rx.empty())
			{
				std::vector<u8> frame;
				if (!s->cable_ok || !s->cable.Pop(frame))
				{
					p->status = USB_RET_NAK;
					return;
				}
				if (frame.size() < 60)
					frame.resize(60, 0);
				const u32 crc = crc32_eth(frame.data(), frame.size());
				const size_t total = frame.size() + 8;
				s->rx.clear();
				s->rx.reserve(total);
				s->rx.push_back(static_cast<u8>(total));
				s->rx.push_back(static_cast<u8>(total >> 8));
				s->rx.insert(s->rx.end(), frame.begin(), frame.end());
				s->rx.push_back(static_cast<u8>(crc));
				s->rx.push_back(static_cast<u8>(crc >> 8));
				s->rx.push_back(static_cast<u8>(crc >> 16));
				s->rx.push_back(static_cast<u8>(crc >> 24));
				s->rx.push_back(0x00); // rx status: no errors
				s->rx.push_back(0x00);
				s->rx_pos = 0;
				AN986LogStatus("RX", frame.data(), frame.size(), s_an986_rx_stat, s_an986_rx_logged);
				if (++s->rx_count <= 4 || s->rx_count % 3600 == 0)
					Console.WriteLn("[TC4 Link] RX frame #%llu (%zu bytes)", static_cast<unsigned long long>(s->rx_count), frame.size());
			}
			const size_t want = usb_packet_size(p);
			const size_t n = std::min(want, s->rx.size() - s->rx_pos);
			usb_packet_copy(p, s->rx.data() + s->rx_pos, n);
			s->rx_pos += n;
			if (s->rx_pos >= s->rx.size())
			{
				s->rx.clear();
				s->rx_pos = 0;
			}
			return;
		}

		if (p->pid == USB_TOKEN_IN && ep == 3)
		{
			// Interrupt status: no TX errors, link up (byte 5 bit 0)
			u8 status[8] = {0, 0, 0, 0, 0, 0x01, 0, 0};
			usb_packet_copy(p, status, std::min<size_t>(sizeof(status), usb_packet_size(p)));
			return;
		}

		p->status = USB_RET_STALL;
	}

	static void handle_destroy(USBDevice* dev)
	{
		if (s_an986_dev == dev)
			s_an986_dev = nullptr;
		AN986State* s = USB_CONTAINER_OF(dev, AN986State, dev);
		s->cable.Close();
		delete s;
	}

	USBDevice* AN986Device::CreateDevice(SettingsInterface& si, u32 port, u32 subtype) const
	{
		AN986State* s = new AN986State();

		unsigned role = 1;
		if (const char* r = std::getenv("TC_LINK_ROLE"); r && (std::strcmp(r, "right") == 0 || std::strcmp(r, "RIGHT") == 0 || std::strcmp(r, "2") == 0))
			role = 2;
		int base = 47320;
		if (const char* bp = std::getenv("TC_LINK_PORT"); bp && *bp)
			base = std::atoi(bp);
		if (base < 1024 || base > 65000)
			base = 47320;
		const u16 local_port = static_cast<u16>(base + 10 + (role - 1));
		const u16 peer_port = static_cast<u16>(base + 10 + (2 - role));

		// Locally administered MAC, different per cabinet
		s->mac = {0x02, 0x00, 0x4E, 0x54, 0x43, static_cast<u8>(0x40 + role)};
		s->eeprom.fill(0xFFFF);
		for (int i = 0; i < 3; i++)
			s->eeprom[i] = static_cast<u16>(s->mac[i * 2] | (s->mac[i * 2 + 1] << 8));

		s->cable_ok = s->cable.Open(local_port, peer_port);
		if (s->cable_ok)
			Console.WriteLn(Color_StrongGreen, "[TC4 Link] AN986 network adapter on USB%u, %s cabinet, UDP %u -> %u",
				port + 1, role == 1 ? "left" : "right", local_port, peer_port);
		else
			Console.Error("[TC4 Link] Could not open UDP port %u; the AN986 adapter has no cable.", local_port);

		s->dev.speed = USB_SPEED_FULL;
		s->desc.full = &s->desc_dev;
		s->desc.str = strings;
		// Cobra's gun driver (usbgun) claims every namco device whose revision is 1.xx, which
		// takes the adapter away from the network driver. TC_LINK_ADAPTER_REV sets another
		// revision (the launcher uses 2 for Cobra); TC4 keeps the 1.01 it was tested with.
		static uint8_t dev_desc_rw[sizeof(dev_descriptor)];
		std::memcpy(dev_desc_rw, dev_descriptor, sizeof(dev_descriptor));
		if (const char* rev = std::getenv("TC_LINK_ADAPTER_REV"); rev && std::atoi(rev) > 0 && std::atoi(rev) < 100)
		{
			dev_desc_rw[13] = static_cast<uint8_t>(std::atoi(rev));
			Console.WriteLn("[TC4 Link] adapter revision set to %d.%02x", std::atoi(rev), dev_desc_rw[12]);
		}
		if (usb_desc_parse_dev(dev_desc_rw, sizeof(dev_desc_rw), s->desc, s->desc_dev) < 0 ||
			usb_desc_parse_config(config_descriptor, sizeof(config_descriptor), s->desc_dev) < 0)
		{
			handle_destroy(&s->dev);
			return nullptr;
		}

		s->dev.klass.handle_attach = usb_desc_attach;
		s->dev.klass.handle_reset = handle_reset;
		s->dev.klass.handle_control = handle_control;
		s->dev.klass.handle_data = handle_data;
		s->dev.klass.unrealize = handle_destroy;
		s->dev.klass.usb_desc = &s->desc;
		s->dev.klass.product_desc = s->desc.str[2];

		usb_desc_init(&s->dev);
		usb_ep_init(&s->dev);
		reset_regs(s);
		s_an986_dev = &s->dev;
		s_an986_vendor_seen = false;
		s_an986_active = false;
		s_an986_wait = 0;
		s_an986_replugs = 0;
		return &s->dev;
	}

	const char* AN986Device::Name() const
	{
		return TRANSLATE_NOOP("USB", "AN986 USB Ethernet (TC4 link)");
	}

	const char* AN986Device::TypeName() const
	{
		return "an986";
	}

	const char* AN986Device::IconName() const
	{
		return ICON_FA_NETWORK_WIRED;
	}

	bool AN986Device::Freeze(USBDevice* dev, StateWrapper& sw) const
	{
		AN986State* s = USB_CONTAINER_OF(dev, AN986State, dev);
		if (!sw.DoMarker("AN986Device"))
			return false;
		sw.DoBytes(s->regs.data(), s->regs.size());
		sw.DoBytes(s->eeprom.data(), s->eeprom.size() * sizeof(u16));
		sw.DoBytes(s->phy.data(), s->phy.size() * sizeof(u16));
		if (sw.IsReading())
		{
			s->tx.clear();
			s->rx.clear();
			s->rx_pos = 0;
		}
		return true;
	}
} // namespace usb_an986

bool AN986Link_HasTraffic()
{
	return s_an986_traffic.load(std::memory_order_relaxed);
}

void AN986Link_DriverRegistered()
{
	if (s_an986_dev && !s_an986_vendor_seen)
	{
		s_an986_active = true;
		s_an986_wait = 0;
	}
}

void AN986Link_FrameTick()
{
	if (!s_an986_active || !s_an986_dev)
		return;
	if (s_an986_vendor_seen || s_an986_replugs >= 5)
	{
		s_an986_active = false;
		return;
	}
	USBPort* port = s_an986_dev->port;
	if (!port)
		return;
	s_an986_wait++;
	if (s_an986_wait == 45 && s_an986_dev->state != USB_STATE_NOTATTACHED)
	{
		Console.WriteLn(Color_StrongGreen, "[TC4 Link] The game's driver has not found the adapter; plugging it in again (try %d).", s_an986_replugs + 1);
		usb_detach(port);
	}
	else if (s_an986_wait == 75)
	{
		if (s_an986_dev->state == USB_STATE_NOTATTACHED)
			usb_attach(port);
		s_an986_replugs++;
		s_an986_wait = -240; // look again in about 4 seconds
	}
}
