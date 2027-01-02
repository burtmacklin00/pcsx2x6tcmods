// SPDX-FileCopyrightText: 2026 TimeCrisis3-Native contributors, PCSX2x6 TC mods (NF)
// SPDX-License-Identifier: GPL-3.0+
//
// Time Crisis 3 two-cabinet link (see CabinetLink.h).
//
// The game's own ILSOCK module keeps doing all of its work (sockets, receive
// queues, worker threads, RPC replies). Only the points where it would talk to
// the i.LINK (FireWire) hardware are replaced:
//   ilsocket Connect/Send/SendTo  -> send the packet to the other emulator
//   thevent WaitEventFlag in the  -> pull packets from the other emulator into
//   ILSOCK receive loop              the game's own queue, else DelayThread(500us)
//   ilink EUI64/NodeId/NodeCount  -> give each cabinet its own identity
//
// Settings (environment variables, read once at start):
//   TC_LINK_ROLE  left | right   (required, turns the link on)
//   TC_LINK_PORT  UDP port of the left copy, right uses PORT+1 (default 47320)

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "CabinetLink.h"

#include "IopMem.h"
#include "R3000A.h"

#include "common/Console.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#ifdef _WIN32
using link_socket_t = SOCKET;
static constexpr link_socket_t LINK_BAD_SOCKET = INVALID_SOCKET;
#define link_close_socket closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using link_socket_t = int;
static constexpr link_socket_t LINK_BAD_SOCKET = -1;
#define link_close_socket close
#endif

namespace
{
	// ------------------------------------------------------------------
	// Packet format (identical to the original ILSOCK 20 byte header).
	// ------------------------------------------------------------------
	using Identity = std::array<u8, 8>;
	using Port = std::array<u8, 2>; // network order bytes, as the guest keeps them

	struct Address
	{
		Port port{};
		Identity identity{};
	};

	struct Packet
	{
		Address destination;
		Address source;
		std::vector<u8> payload;
	};

	constexpr size_t HEADER_SIZE = 20;
	constexpr size_t MAX_PAYLOAD = 492;

	// Small "I'm here" message so each copy knows the other one is running.
	constexpr std::array<u8, 8> HELLO = {'T', 'C', 'L', 'N', 'K', 'H', 'I', '1'};

	std::optional<Address> decode_address(const u8* bytes)
	{
		if (bytes[1] != 0x3c)
			return std::nullopt;
		Address result;
		std::copy_n(bytes + 2, 2, result.port.begin());
		std::copy_n(bytes + 4, 8, result.identity.begin());
		return result;
	}

	std::vector<u8> encode_packet(const Packet& p)
	{
		std::vector<u8> bytes(HEADER_SIZE + p.payload.size());
		std::copy(p.destination.identity.begin(), p.destination.identity.end(), bytes.begin());
		std::copy(p.destination.port.begin(), p.destination.port.end(), bytes.begin() + 8);
		std::copy(p.source.port.begin(), p.source.port.end(), bytes.begin() + 10);
		std::copy(p.source.identity.begin(), p.source.identity.end(), bytes.begin() + 12);
		std::copy(p.payload.begin(), p.payload.end(), bytes.begin() + 20);
		return bytes;
	}

	std::optional<Packet> decode_packet(const u8* bytes, size_t size)
	{
		if (size < HEADER_SIZE || size - HEADER_SIZE > MAX_PAYLOAD)
			return std::nullopt;
		Packet p;
		std::copy_n(bytes, 8, p.destination.identity.begin());
		std::copy_n(bytes + 8, 2, p.destination.port.begin());
		std::copy_n(bytes + 10, 2, p.source.port.begin());
		std::copy_n(bytes + 12, 8, p.source.identity.begin());
		p.payload.assign(bytes + 20, bytes + size);
		return p;
	}

	// ------------------------------------------------------------------
	// IOP RAM access with bounds checks (no exceptions in this build).
	// ------------------------------------------------------------------
	struct GuestRam
	{
		u8* mem;
		u32 size;

		bool valid(u32 address, size_t bytes) const
		{
			const u32 segment = address & 0xe0000000U;
			if (segment != 0 && segment != 0x80000000U && segment != 0xa0000000U)
				return false;
			const u32 p = address & 0x1fffffffU;
			return p <= size && bytes <= size - p;
		}
		u8* ptr(u32 address) const { return mem + (address & 0x1fffffffU); }
		u32 read32(u32 address) const
		{
			if (!valid(address, 4))
				return 0;
			const u8* p = ptr(address);
			return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24;
		}
		void write(u32 address, const u8* bytes, size_t n)
		{
			if (valid(address, n))
				std::memcpy(ptr(address), bytes, n);
		}
		void write32(u32 address, u32 v)
		{
			const u8 b[4] = {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)};
			write(address, b, 4);
		}
	};

	GuestRam memory() { return GuestRam{iopMem->Main, Ps2MemSize::ExposedIopRam}; }

	// ------------------------------------------------------------------
	// Known ILSOCK 2.2 builds (addresses relative to the module).
	// ------------------------------------------------------------------
	struct ModuleProfile
	{
		const char* name;
		u32 extent, open_export, recv_export, receive_entry, wait_return, globals_delta;
	};
	constexpr ModuleProfile TC3_PROFILE{"TC3 TST3", 0x2930, 0x1448, 0x238c, 0x214c, 0x21a4, 0};
	constexpr ModuleProfile RIDGE_PROFILE{"Ridge Racer V RRV3/A", 0x29d0, 0x1410, 0x2428, 0x21e8, 0x2240, 0xa0};
	constexpr std::array<ModuleProfile, 2> PROFILES{TC3_PROFILE, RIDGE_PROFILE};

	bool is_original_module(const GuestRam& ram, u32 base, bool registration, const ModuleProfile& pr)
	{
		if (!base || !ram.valid(base, pr.extent))
			return false;
		const u32 wait = pr.wait_return;
		return (!registration || ram.read32(base) == 0x41c00000) && (ram.read32(base + 8) & 0xffff) == 0x202 &&
			   ram.read32(base + 20 + 8 * 4) == base + pr.open_export &&
			   ram.read32(base + 20 + 14 * 4) == base + pr.recv_export &&
			   ram.read32(base + pr.receive_entry) == 0x27bdffc8 &&
			   ram.read32(base + wait - 0x10) == 0x8e440050 &&
			   ram.read32(base + wait - 0xc) == 0x24060011 &&
			   ram.read32(base + wait - 4) == 0x27a70010 &&
			   ram.read32(base + wait) == 0x0440002c;
	}

	// ------------------------------------------------------------------
	// Put a received packet into the game's own ILSOCK receive queue.
	// ------------------------------------------------------------------
	enum class Outcome
	{
		Queued,
		ForeignDestination,
		NoSocket,
		Full,
		NoBuffers,
		InvalidState
	};

	u32 id_word(const Identity& id, unsigned i)
	{
		return u32(id[i]) | u32(id[i + 1]) << 8 | u32(id[i + 2]) << 16 | u32(id[i + 3]) << 24;
	}

	Outcome inject(GuestRam& ram, u32 base, const ModuleProfile& pr, const Packet& packet)
	{
		const u32 g = pr.globals_delta;
		if (!ram.valid(base, pr.extent))
			return Outcome::InvalidState;
		const u32 nsockets = ram.read32(base + 0x28e0 + g), array = ram.read32(base + 0x2904 + g);
		const u32 maximum = ram.read32(base + 0x28e4 + g);
		if (nsockets == 0 || nsockets > 64 || !array || !ram.valid(array, nsockets * 4) || maximum > MAX_PAYLOAD)
			return Outcome::InvalidState;
		if (packet.payload.size() > MAX_PAYLOAD)
			return Outcome::InvalidState;
		const std::vector<u8> encoded = encode_packet(packet);

		const u32 low = id_word(packet.destination.identity, 0), high = id_word(packet.destination.identity, 4);
		// The original callback ORs the individual GUID word matches.
		if (low != ram.read32(base + 0x2918 + g) && high != ram.read32(base + 0x291c + g) &&
			low != 0xffffffffU && high != 0xffffffffU)
			return Outcome::ForeignDestination;

		const u32 dst = u32(packet.destination.port[0]) | u32(packet.destination.port[1]) << 8;
		const u32 src = u32(packet.source.port[0]) | u32(packet.source.port[1]) << 8;
		u32 socket = 0;
		for (u32 i = 0; i < nsockets; ++i)
		{
			const u32 candidate = ram.read32(array + 4 * i);
			if (!candidate)
				continue;
			if (!ram.valid(candidate, 0x54))
				return Outcome::InvalidState;
			const u32 remote = ram.read32(candidate + 4);
			if (ram.read32(candidate + 8) == dst && (s32(remote) < 0 || remote == src))
			{
				socket = candidate;
				break;
			}
		}
		if (!socket)
			return Outcome::NoSocket;

		const u32 write = ram.read32(socket + 0x44), read = ram.read32(socket + 0x48), capacity = ram.read32(socket + 0x4c);
		if (capacity != 8 || write >= capacity || read >= capacity)
			return Outcome::InvalidState;
		const u32 used = (write + capacity - read) % capacity;
		if (used + 1 >= capacity)
			return Outcome::Full;
		const u32 node = ram.read32(base + 0x2920 + g);
		if (!node)
			return Outcome::NoBuffers;
		if (!ram.valid(node, 0x24))
			return Outcome::InvalidState;
		const u32 next = ram.read32(node), payload = ram.read32(node + 0x20);
		const u32 length = static_cast<u32>(std::min<size_t>(packet.payload.size(), maximum));
		if ((next && !ram.valid(next, 8)) || !payload || !ram.valid(payload, length))
			return Outcome::InvalidState;
		const u32 event = ram.read32(socket + 0x50);
		if (used == 0 && s32(event) <= 0)
			return Outcome::InvalidState;

		// Everything checked; now change guest RAM.
		ram.write32(base + 0x2920 + g, next);
		if (next)
			ram.write32(next + 4, 0);
		ram.write32(node + 8, length);
		ram.write(node + 0xc, encoded.data(), HEADER_SIZE);
		if (length)
			ram.write(payload, packet.payload.data(), length);
		ram.write32(socket + 0x24 + 4 * write, node);
		ram.write32(socket + 0x44, (write + 1) % capacity);
		return Outcome::Queued;
	}

	// ------------------------------------------------------------------
	// Localhost UDP transport with a receive thread.
	// ------------------------------------------------------------------
	class Transport
	{
	public:
		bool open(u16 local_port, u16 peer_port)
		{
#ifdef _WIN32
			WSADATA wsa;
			if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
				return false;
#endif
			m_socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (m_socket == LINK_BAD_SOCKET)
				return false;

			sockaddr_in local{};
			local.sin_family = AF_INET;
			local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			local.sin_port = htons(local_port);
			if (::bind(m_socket, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
			{
				link_close_socket(m_socket);
				m_socket = LINK_BAD_SOCKET;
				return false;
			}

			// Wake up regularly so the thread can send its "hello".
#ifdef _WIN32
			DWORD timeout = 100;
			setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
			timeval timeout{0, 100000};
			setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
			m_peer = {};
			m_peer.sin_family = AF_INET;
			m_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			m_peer.sin_port = htons(peer_port);

			m_thread = std::thread([this]() { thread_main(); });
			m_thread.detach(); // lives as long as the emulator process
			return true;
		}

		bool send(const Packet& packet)
		{
			const std::vector<u8> bytes = encode_packet(packet);
			return send_raw(bytes.data(), bytes.size());
		}

		std::optional<Packet> pop()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_queue.empty())
				return std::nullopt;
			Packet p = std::move(m_queue.front());
			m_queue.pop_front();
			return p;
		}

		// True if the other copy said hello in the last 3 seconds.
		bool peer_alive() const
		{
			const s64 last = m_last_hello.load(std::memory_order_acquire);
			return last != 0 && (now_ms() - last) < 3000;
		}

	private:
		static s64 now_ms()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count();
		}

		bool send_raw(const u8* data, size_t size)
		{
			const auto sent = ::sendto(m_socket, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
				reinterpret_cast<const sockaddr*>(&m_peer), sizeof(m_peer));
			return sent == static_cast<decltype(sent)>(size);
		}

		void thread_main()
		{
			std::array<u8, HEADER_SIZE + MAX_PAYLOAD + 64> buffer;
			s64 last_send = 0;
			bool announced = false;
			for (;;)
			{
				const s64 t = now_ms();
				if (t - last_send >= 250)
				{
					send_raw(HELLO.data(), HELLO.size());
					last_send = t;
				}

				sockaddr_in from{};
#ifdef _WIN32
				int from_len = sizeof(from);
#else
				socklen_t from_len = sizeof(from);
#endif
				const auto got = ::recvfrom(m_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()),
					0, reinterpret_cast<sockaddr*>(&from), &from_len);
				if (got <= 0)
				{
#ifdef _WIN32
					// Windows reports ICMP "port unreachable" from an earlier send
					// (other copy not started yet) as WSAECONNRESET; ignore it.
					if (WSAGetLastError() != WSAECONNRESET && WSAGetLastError() != WSAETIMEDOUT)
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
					continue;
				}
				if (from.sin_port != m_peer.sin_port || from.sin_addr.s_addr != m_peer.sin_addr.s_addr)
					continue;

				const size_t size = static_cast<size_t>(got);
				if (size == HELLO.size() && std::memcmp(buffer.data(), HELLO.data(), HELLO.size()) == 0)
				{
					m_last_hello.store(t, std::memory_order_release);
					if (!announced)
					{
						Console.WriteLn(Color_StrongGreen, "[TC Link] Other emulator copy found.");
						announced = true;
					}
					continue;
				}

				std::optional<Packet> packet = decode_packet(buffer.data(), size);
				if (!packet)
					continue;
				m_last_hello.store(t, std::memory_order_release);
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_queue.size() < 256)
					m_queue.push_back(std::move(*packet));
			}
		}

		link_socket_t m_socket = LINK_BAD_SOCKET;
		sockaddr_in m_peer{};
		std::thread m_thread;
		std::mutex m_mutex;
		std::deque<Packet> m_queue;
		std::atomic<s64> m_last_hello{0};
	};

	// ------------------------------------------------------------------
	// Link state.
	// ------------------------------------------------------------------
	struct State
	{
		Transport transport;
		const ModuleProfile* profile = nullptr;
		u32 module = 0, delay = 0, thbase = 0;
		unsigned role = 0;
		u64 sent = 0, received = 0;
		Identity local{}, peer{};
		std::optional<Packet> pending; // received but the game's queue was full
	};
	State* s_state = nullptr;

	bool enabled()
	{
		static const bool value = []() {
			const char* role = std::getenv("TC_LINK_ROLE");
			if (!role || !*role)
				return false;
			unsigned r = 0;
			if (std::strcmp(role, "left") == 0 || std::strcmp(role, "LEFT") == 0 || std::strcmp(role, "1") == 0)
				r = 1;
			else if (std::strcmp(role, "right") == 0 || std::strcmp(role, "RIGHT") == 0 || std::strcmp(role, "2") == 0)
				r = 2;
			else
			{
				Console.Error("[TC Link] TC_LINK_ROLE must be left or right; link is off.");
				return false;
			}
			int base_port = 47320;
			if (const char* port = std::getenv("TC_LINK_PORT"); port && *port)
				base_port = std::atoi(port);
			if (base_port < 1024 || base_port > 65000)
				base_port = 47320;

			static State state;
			state.role = r;
			state.local = {0x08, 0x00, 0x46, 0x32, 0x54, 0x43, 0x33, static_cast<u8>(r)};
			state.peer = state.local;
			state.peer[7] = static_cast<u8>(3 - r);
			const u16 local_port = static_cast<u16>(base_port + (r - 1));
			const u16 peer_port = static_cast<u16>(base_port + (2 - r));
			if (!state.transport.open(local_port, peer_port))
			{
				Console.Error("[TC Link] Could not open UDP port %u (is another %s copy already running?). Link is off.",
					local_port, r == 1 ? "left" : "right");
				return false;
			}
			s_state = &state;
			Console.WriteLn(Color_StrongGreen, "[TC Link] %s cabinet, UDP %u -> %u. Waiting for the game's link module.",
				r == 1 ? "Left" : "Right", local_port, peer_port);
			return true;
		}();
		return value;
	}

	int finish(s32 result)
	{
		psxRegs.GPR.n.v0 = static_cast<u32>(result);
		psxRegs.pc = psxRegs.GPR.n.ra;
		return 1;
	}

	bool module_ok(const GuestRam& ram)
	{
		return s_state->profile && is_original_module(ram, s_state->module, false, *s_state->profile);
	}

	std::optional<u32> socket_address(const GuestRam& ram, u32 id)
	{
		const u32 base = s_state->module;
		if (!module_ok(ram))
			return std::nullopt;
		const u32 g = s_state->profile->globals_delta;
		const u32 count = ram.read32(base + 0x28e0 + g), array = ram.read32(base + 0x2904 + g);
		if (!array || count > 64 || id >= count || !ram.valid(array, count * 4))
			return std::nullopt;
		const u32 socket = ram.read32(array + id * 4);
		if (!socket || !ram.valid(socket, 0x54))
			return std::nullopt;
		return socket;
	}

	void poll_packets(GuestRam& ram)
	{
		for (unsigned i = 0; i < 64; ++i)
		{
			std::optional<Packet> packet = std::move(s_state->pending);
			s_state->pending.reset();
			if (!packet)
				packet = s_state->transport.pop();
			if (!packet)
				break;
			const Outcome outcome = inject(ram, s_state->module, *s_state->profile, *packet);
			if (outcome == Outcome::Queued)
			{
				++s_state->received;
				if (s_state->received <= 8 || s_state->received % 3600 == 0)
					Console.WriteLn("[TC Link] RX #%llu (%zu bytes)", static_cast<unsigned long long>(s_state->received),
						packet->payload.size());
			}
			else if (outcome == Outcome::Full || outcome == Outcome::NoBuffers)
			{
				// Keep it for the next time the game checks its queue.
				s_state->pending = std::move(packet);
				break;
			}
			else
			{
				static unsigned dropped = 0;
				if (++dropped <= 16)
					Console.Warning("[TC Link] Packet not queued (reason %u).", static_cast<unsigned>(outcome));
			}
		}
	}

	// thevent WaitEventFlag, only when called from the ILSOCK receive loop.
	int wait_event()
	{
		GuestRam ram = memory();
		const auto& r = psxRegs.GPR.n;
		if (!module_ok(ram) || !s_state->delay || r.ra != s_state->module + s_state->profile->wait_return ||
			r.a1 != 1 || r.a2 != 0x11 || !ram.valid(r.s2, 0x54) || ram.read32(r.s2 + 0x50) != r.a0)
			return 0;
		const u32 g = s_state->profile->globals_delta;
		const u32 count = ram.read32(s_state->module + 0x28e0 + g), array = ram.read32(s_state->module + 0x2904 + g);
		bool ours = false;
		if (count <= 64 && array && ram.valid(array, count * 4))
			for (u32 i = 0; i < count; ++i)
				ours |= ram.read32(array + 4 * i) == r.s2;
		if (!ours)
			return 0;
		poll_packets(ram);
		if (ram.read32(r.s2 + 0x44) != ram.read32(r.s2 + 0x48))
			return finish(0);
		// Nothing yet: run the game's own DelayThread(500us). It returns 0 to the
		// original loop, which checks its queue again.
		psxRegs.GPR.n.a0 = 500;
		psxRegs.pc = s_state->delay;
		return 1;
	}

	int trace_bind()
	{
		static bool once = false;
		if (!once)
		{
			once = true;
			Console.WriteLn(Color_StrongGreen, "[TC Link] Game opened its link sockets.");
		}
		return 0;
	}

	int connect_socket()
	{
		GuestRam ram = memory();
		auto& r = psxRegs.GPR.n;
		const std::optional<u32> socket = socket_address(ram, r.a0);
		if (!socket)
			return finish(-2004);
		if (!r.a1 || r.a2 < 12 || !ram.valid(r.a1, 12))
			return finish(-2006);
		const u8* p = ram.ptr(r.a1);
		if (p[1] != 0x3c && p[1] != 0)
			return finish(-2006);
		if (p[1] == 0)
		{
			ram.write32(*socket + 4, 0xffffffff);
			ram.write32(*socket + 12, 0);
			ram.write32(*socket + 16, 0);
			ram.write32(*socket, ram.read32(*socket) & ~2U);
			return finish(0);
		}
		std::optional<Address> remote = decode_address(p);
		const Identity all_zero{}, broadcast{255, 255, 255, 255, 255, 255, 255, 255};
		if (remote->identity == all_zero)
			remote->identity = s_state->local;
		if (remote->identity != broadcast && remote->identity != s_state->local && remote->identity != s_state->peer)
			return finish(-1021);
		ram.write32(*socket + 4, u32(remote->port[0]) | u32(remote->port[1]) << 8);
		ram.write32(*socket + 12, id_word(remote->identity, 0));
		ram.write32(*socket + 16, id_word(remote->identity, 4));
		ram.write32(*socket, ram.read32(*socket) | 2U);
		Console.WriteLn("[TC Link] Game socket %u connected.", r.a0);
		return finish(0);
	}

	int send_common(bool to)
	{
		GuestRam ram = memory();
		auto& r = psxRegs.GPR.n;
		const std::optional<u32> socket = socket_address(ram, r.a0);
		if (!socket)
			return finish(-2004);
		const u32 g = s_state->profile->globals_delta;
		const u32 maximum = ram.read32(s_state->module + 0x28e4 + g);
		if (r.a2 > maximum || r.a2 > MAX_PAYLOAD || !ram.valid(r.a1, r.a2))
			return finish(-2007);

		Packet packet;
		if (to)
		{
			if (!ram.valid(r.sp + 16, 8))
				return finish(-2006);
			const u32 address = ram.read32(r.sp + 16), length = ram.read32(r.sp + 20);
			if (!address || length < 12 || !ram.valid(address, 12))
				return finish(-2006);
			std::optional<Address> decoded = decode_address(ram.ptr(address));
			if (!decoded)
				return finish(-2006);
			packet.destination = *decoded;
		}
		else
		{
			const u32 remote = ram.read32(*socket + 4);
			if (s32(remote) < 0)
				return finish(-2005);
			packet.destination.port = {static_cast<u8>(remote), static_cast<u8>(remote >> 8)};
			const u32 guid0 = ram.read32(*socket + 12), guid1 = ram.read32(*socket + 16);
			for (unsigned i = 0; i < 4; ++i)
			{
				packet.destination.identity[i] = static_cast<u8>(guid0 >> (8 * i));
				packet.destination.identity[i + 4] = static_cast<u8>(guid1 >> (8 * i));
			}
		}
		const Identity broadcast{255, 255, 255, 255, 255, 255, 255, 255};
		if (packet.destination.identity != s_state->local && packet.destination.identity != s_state->peer &&
			packet.destination.identity != broadcast)
			return finish(-1021);

		u32 local = ram.read32(*socket + 8);
		if (s32(local) < 0)
		{
			// Same ephemeral port choice as the original module.
			for (unsigned attempt = 0; attempt < 0x4000; ++attempt)
			{
				const u32 counter = ram.read32(s_state->module + 0x2900 + g);
				const u32 port = 0xc000U + (counter & 0x3fffU);
				ram.write32(s_state->module + 0x2900 + g, counter + 1);
				local = ((port & 255) << 8) | (port >> 8);
				bool taken = false;
				const u32 count = ram.read32(s_state->module + 0x28e0 + g), array = ram.read32(s_state->module + 0x2904 + g);
				for (u32 i = 0; i < count && i < 64; ++i)
				{
					const u32 s = ram.read32(array + 4 * i);
					if (s && ram.valid(s, 12) && ram.read32(s + 8) == local)
						taken = true;
				}
				if (!taken)
					break;
			}
			ram.write32(*socket + 8, local);
		}
		packet.source.port = {static_cast<u8>(local), static_cast<u8>(local >> 8)};
		packet.source.identity = s_state->local;
		const u8* source = ram.ptr(r.a1);
		packet.payload.assign(source, source + r.a2);

		if (packet.destination.identity == s_state->local)
		{
			const Outcome outcome = inject(ram, s_state->module, *s_state->profile, packet);
			return finish(outcome == Outcome::Queued ? static_cast<s32>(r.a2) : 0);
		}
		if (!s_state->transport.send(packet))
			return finish(0); // try again later, like a busy bus

		++s_state->sent;
		if (s_state->sent <= 8 || s_state->sent % 3600 == 0)
			Console.WriteLn("[TC Link] TX #%llu (%u bytes)", static_cast<unsigned long long>(s_state->sent), r.a2);
		return finish(static_cast<s32>(r.a2));
	}

	int send_socket() { return send_common(false); }
	int send_to_socket() { return send_common(true); }

	int eui64()
	{
		GuestRam ram = memory();
		const u32 target = psxRegs.GPR.n.a0;
		if (!target || !ram.valid(target, 8))
			return finish(-1006);
		// The original swaps each EUI64 word after reading it; undo that so the
		// identity it keeps is exactly ours.
		std::array<u8, 8> raw{};
		for (unsigned i = 0; i < 8; ++i)
			raw[i] = s_state->local[(i & ~3U) + (3 - (i & 3U))];
		ram.write(target, raw.data(), raw.size());
		return finish(0);
	}

	int node_id() { return finish(static_cast<s32>(0xffc0 | s_state->role)); }
	int node_count() { return finish(s_state->transport.peer_alive() ? 2 : 1); }
} // namespace

CabinetLinkHLE CabinetLink_ImportHLE(const std::string& library, u16 index)
{
	if (!enabled())
		return nullptr;
	if (library == "thevent" && index == 10)
		return wait_event;
	if (library == "ilink")
	{
		if (index == 27)
			return eui64;
		if (index == 28)
			return node_id;
		if (index == 29)
			return node_count;
	}
	if (library == "ilsocket")
	{
		if (index == 10)
			return trace_bind;
		if (index == 11)
			return connect_socket;
		if (index == 12)
			return send_socket;
		if (index == 13)
			return send_to_socket;
	}
	return nullptr;
}

void CabinetLink_RegisterExports(u32 table)
{
	if (!enabled())
		return;
	GuestRam ram = memory();
	if (!ram.valid(table, 20))
		return;
	const std::string name = iopMemReadString(table + 12, 8);
	if (name == "thbase" && ram.valid(table, 20 + 34 * 4))
	{
		const u32 target = ram.read32(table + 20 + 33 * 4); // DelayThread
		if (target && ram.valid(target, 8))
		{
			s_state->delay = target;
			s_state->thbase = table;
		}
	}
	if (name == "ilsocket")
	{
		for (const ModuleProfile& profile : PROFILES)
		{
			if (is_original_module(ram, table, true, profile))
			{
				s_state->module = table;
				s_state->profile = &profile;
				Console.WriteLn(Color_StrongGreen, "[TC Link] Game link module found (%s).", profile.name);
				return;
			}
		}
		Console.Error("[TC Link] This game's ILSOCK link module is not a known version; link not attached.");
	}
}

void CabinetLink_ReleaseExports(u32 table)
{
	if (!s_state)
		return;
	if (table == s_state->module)
	{
		s_state->module = 0;
		s_state->profile = nullptr;
	}
	if (table == s_state->thbase)
	{
		s_state->thbase = 0;
		s_state->delay = 0;
	}
}

extern bool FMVstarted;

bool CabinetLink_GameLoaded()
{
	static bool loaded = false;
	if (loaded)
		return true;
#ifdef _WIN32
	// Manual-reset event shared by the emulator copies of this user session. It goes away
	// when the last copy closes, so each launch starts unset.
	static HANDLE event = CreateEventW(nullptr, TRUE, FALSE, L"Local\\PCSX2x6_TC_GameLoaded");
	if (FMVstarted)
	{
		if (event)
			SetEvent(event);
		loaded = true;
	}
	else if (event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
	{
		Console.WriteLn(Color_StrongGreen, "[TC Link] The other cabinet reports the game has loaded.");
		loaded = true;
	}
#else
	loaded = FMVstarted;
#endif
	return loaded;
}

bool CabinetLink_BothReady()
{
	static bool ready = false;
	if (ready)
		return true;
#ifdef _WIN32
	static const bool is_right = []() {
		const char* role = std::getenv("TC_LINK_ROLE");
		return role && (std::strcmp(role, "right") == 0 || std::strcmp(role, "RIGHT") == 0 || std::strcmp(role, "2") == 0);
	}();
	static const bool linked = []() {
		const char* role = std::getenv("TC_LINK_ROLE");
		return role && *role;
	}();
	if (!linked)
	{
		ready = FMVstarted;
		return ready;
	}
	static HANDLE right_event = CreateEventW(nullptr, TRUE, FALSE, L"Local\\PCSX2x6_TC_RightInAttract");
	if (is_right)
	{
		if (FMVstarted)
		{
			if (right_event)
				SetEvent(right_event);
			ready = true;
		}
	}
	else if (right_event && WaitForSingleObject(right_event, 0) == WAIT_OBJECT_0)
	{
		Console.WriteLn(Color_StrongGreen, "[TC Link] The right cabinet has reached its attract mode.");
		ready = true;
	}
#else
	ready = FMVstarted;
#endif
	return ready;
}

void CabinetLink_StartTogether()
{
#ifdef _WIN32
	const char* role = std::getenv("TC_LINK_ROLE");
	if (!role || !*role)
		return;
	if (const char* on = std::getenv("TC_START_TOGETHER"); on && std::atoi(on) == 0)
		return;
	const bool left = (role[0] == 'l' || role[0] == 'L');
	// One manual-reset event per side; they disappear when both copies have closed.
	HANDLE mine = CreateEventW(nullptr, TRUE, FALSE, left ? L"Local\\PCSX2x6_TC_Loaded_L" : L"Local\\PCSX2x6_TC_Loaded_R");
	HANDLE other = CreateEventW(nullptr, TRUE, FALSE, left ? L"Local\\PCSX2x6_TC_Loaded_R" : L"Local\\PCSX2x6_TC_Loaded_L");
	if (mine)
		SetEvent(mine);
	if (!other)
		return;
	if (WaitForSingleObject(other, 0) == WAIT_OBJECT_0)
	{
		Console.WriteLn(Color_StrongGreen, "[TC Link] The other cabinet was already loaded; starting now.");
		return;
	}
	if (AN986Link_HasTraffic())
	{
		// The game's own link (TC4 / Cobra) is already talking. Freezing this copy here would cut that
		// link off for as long as the other copy still needs, and the other cabinet then shows this one
		// as not ready (link play crossed out). Keep running instead.
		Console.WriteLn(Color_StrongGreen, "[TC Link] Loaded first; game link is live, not pausing.");
		return;
	}
	Console.WriteLn(Color_StrongGreen, "[TC Link] Loaded first; holding for the other cabinet.");
	const DWORD t0 = GetTickCount();
	const DWORD res = WaitForSingleObject(other, 30000); // safety limit only
	Console.WriteLn(Color_StrongGreen, "[TC Link] %s after %u ms.", res == WAIT_OBJECT_0 ? "Other cabinet loaded, starting together" : "Other cabinet did not report in, starting anyway",
		static_cast<unsigned>(GetTickCount() - t0));
#endif
}

// Single copy (NF): tell the launcher the game has loaded, so it can take its loading picture down.
// The launcher makes the event first and keeps it open; setting it twice or with no launcher is harmless.
// (NF) Vampire Night has no opening movie for fast boot to stop at; this is its "the game is up" sign.
std::atomic<bool> g_tc_vn_up{false};
void CabinetLink_SingleLoaded()
{
#ifdef _WIN32
	static bool done = false;
	if (done)
		return;
	done = true;
	const char* role = std::getenv("TC_LINK_ROLE");
	// A linked copy has its own event, one per side, for the loading picture over its half of the screen.
	const wchar_t* name = L"Local\\PCSX2x6_TC_Loaded_S";
	if (role && *role)
		name = (role[0] == 'l' || role[0] == 'L' || role[0] == '1') ? L"Local\\PCSX2x6_TC_LoadPic_L" : L"Local\\PCSX2x6_TC_LoadPic_R";
	if (HANDLE e = CreateEventW(nullptr, TRUE, FALSE, name))
		SetEvent(e); // (left open on purpose: it goes when the emulator closes)
	Console.WriteLn(Color_StrongGreen, "[TC Single] Game loaded: launcher told to take the loading picture down.");
#endif
}

// Boot lockstep (NF): while both linked copies are fast booting, neither may run more than a
// few frames ahead of the other, so a slow start on one side cannot leave it far behind.
#ifdef _WIN32
namespace
{
	struct BootShared
	{
		volatile LONG frame[2];
		volatile LONG done[2];
	};
	BootShared* bs_shared = nullptr;
	int bs_me = -1;
	bool bs_off = false;
	DWORD bs_waited_ms = 0;

	void BootSyncOpen()
	{
		if (bs_shared || bs_off)
			return;
		const char* role = std::getenv("TC_LINK_ROLE");
		const char* on = std::getenv("TC_START_TOGETHER");
		if (!role || !*role || (on && std::atoi(on) == 0))
		{
			bs_off = true;
			return;
		}
		bs_me = (role[0] == 'l' || role[0] == 'L') ? 0 : 1;
		HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(BootShared), L"Local\\PCSX2x6_TC_BootSync");
		if (map)
			bs_shared = static_cast<BootShared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BootShared)));
		if (!bs_shared)
		{
			bs_off = true;
			return;
		}
		bs_shared->frame[bs_me] = 0;
		bs_shared->done[bs_me] = 0;
		if (bs_me == 0) // the left copy starts first: clear what an earlier run left behind
		{
			bs_shared->frame[1] = 0;
			bs_shared->done[1] = 0;
		}
	}
} // namespace

void CabinetLink_BootSync(u32 frame)
{
	BootSyncOpen();
	if (!bs_shared)
		return;
	const int other = 1 - bs_me;
	InterlockedExchange(&bs_shared->frame[bs_me], static_cast<LONG>(frame));
	// Wait while this copy is ahead. Safety limits only: 25 s for the other copy to appear at
	// all, and 20 s in total of waiting on a copy that has stopped moving.
	LONG last = bs_shared->frame[other];
	DWORD stuck = 0;
	while (!bs_shared->done[other] && static_cast<LONG>(frame) > bs_shared->frame[other] + 3)
	{
		Sleep(1);
		const LONG cur = bs_shared->frame[other];
		if (cur != last)
		{
			last = cur;
			stuck = 0;
		}
		else if (++stuck > (cur == 0 ? 25000u : 4000u) || ++bs_waited_ms > 60000u)
		{
			Console.Warning("[TC Link] The other cabinet is not keeping up; boot lockstep released.");
			bs_shared->done[bs_me] = 1;
			bs_shared = nullptr;
			bs_off = true;
			return;
		}
	}
}

void CabinetLink_BootSyncDone()
{
	if (bs_shared)
		bs_shared->done[bs_me] = 1;
}
#else
void CabinetLink_BootSync(u32) {}
void CabinetLink_BootSyncDone() {}
#endif

// ---------------------------------------------------------------------------------------
// Link outputs (NF): Hook of the Reaper / MAME-style network outputs for the two linked
// copies. Based on the single-cabinet ArcadeOutputs of the parent emulator, with the same
// signals, but: the game names end in _2p, the left copy is the only one HOTR talks to
// (TCP 127.0.0.1:8000), and the right copy hands its events to the left copy over
// localhost UDP, where they come out as P2_ signals.
// ---------------------------------------------------------------------------------------
#ifdef _WIN32
#include "Memory.h"
#include "R5900.h"
#include <cmath>
#include "DEV9/ACCardReader.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "Host.h"
#include "fmt/format.h"

namespace
{
	struct LoProfile
	{
		const char* id;
		const char* name;
		u32 ammo1, ammo2, life;
		bool jvs;
		int maxAmmo;
		unsigned int recoilMask;
		bool impacts;
		int weapons = 0;      // >0: ammo2 is the first of this many per-weapon counts...
		int weapon_sel = 0;   // ...and the selected weapon's number is at this offset from ammo2
		u32 p2Ammo = 0, p2Life = 0; // second player in the same session (Vampire Night); single-copy mode only
	};
	constexpr LoProfile lo_profiles[] = {
		{"NM00021", "cobra_2p", 0x59ae98, 0x59c0f0, 0x59bb60, false, 9, 0, false},
		// TC4: the same four counts in a row; the selected weapon (0-3) is 32 bytes after the first
		{"NM00032", "tc4_2p", 0xa46510, 0xa6d9c4, 0xa6d854, true, 999, 0x80, true, 4, 32},
		// TC3: handgun, machine gun, shotgun, grenade counts in a row; the selected weapon (0-3) just before them
		{"NM00012", "tc3_2p", 0x379da8, 0x187c434, 0x187c2c0, true, 999, 0x10, false, 4, -4},
		// Vampire Night: both players in one copy (same values as the parent emulator's ArcadeOutputs)
		{"NM00003", "vnight", 0x3cbbc4, 0x3cbbc4, 0x3cbbb0, false, 8, 0, false, 0, 0, 0x3cbe78, 0x3cbe64},
	};

	const LoProfile* lo_profile = nullptr;
	int lo_role = 0; // 1 = left (talks to HOTR), 2 = right (reports to the left copy)
	bool lo_single = false; // one copy on its own (TC_OUTPUTS_SINGLE=1): original game names, no second cabinet
	std::string lo_name;
	struct LoSecond
	{
		int ammo = 0, previous = -1, life = -1, candidate = -1;
		long long lifeSince = 0, recoilEnd = 0, damageEnd = 0;
		bool recoil = false, damage = false;
	} lo_p2;
	SOCKET lo_listener = INVALID_SOCKET, lo_udp = INVALID_SOCKET;
	sockaddr_in lo_left_addr = {};
	std::vector<SOCKET> lo_clients;
	bool lo_wsa = false;

	std::atomic<unsigned int> lo_jvs_byte1{0}, lo_jvs_byte2{0}, lo_jvs_shots{0};
	long long lo_impact_since = -1;
	bool lo_impact_sent = false;
	bool lo_recoil = false, lo_damage = false, lo_impact = false;
	long long lo_recoil_end = 0, lo_damage_end = 0, lo_impact_end = 0;
	int lo_previous = -1, lo_ammo = 0, lo_life = -1, lo_candidate = -1;
	long long lo_gap = -1, lo_life_since = 0;
	int lo_p2_ammo = 0, lo_p2_life = 0; // last values reported by the right copy
	std::atomic<bool> lo_trigger_down{false};
	std::atomic<long long> lo_trigger_since{0};
	std::atomic<unsigned int> lo_charge_shots{0};
	int lo_charge_ms = 0; // Cobra: trigger held this long, then released = one more shot
	int lo_ammo_off = 0, lo_ammo_logs = 0;
	u32 lo_ammo_sum = 0;
	long long lo_ammo_log_at = 0;

	int lo_out_port = 8000, lo_udp_port = 47340;
	bool lo_udp_bound = false;
	long long lo_retry_at = 0;

	// Left copy: open the HOTR port and the port the right copy reports to. Either can still be
	// held for a moment by an emulator that is closing, so this is tried again until it works.
	bool LoOpenLeft()
	{
		u_long nonblock = 1;
		if (!lo_udp_bound && lo_udp != INVALID_SOCKET)
			lo_udp_bound = (bind(lo_udp, reinterpret_cast<const sockaddr*>(&lo_left_addr), sizeof(lo_left_addr)) != SOCKET_ERROR);
		if (lo_listener == INVALID_SOCKET)
		{
			SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			BOOL exclusive = TRUE;
			sockaddr_in addr = {};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(static_cast<u16>(lo_out_port));
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			if (l != INVALID_SOCKET)
			{
				setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
				if (bind(l, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR || listen(l, 4) == SOCKET_ERROR ||
					ioctlsocket(l, FIONBIO, &nonblock) == SOCKET_ERROR)
					closesocket(l);
				else
					lo_listener = l;
			}
		}
		return lo_listener != INVALID_SOCKET && lo_udp_bound;
	}

	long long LoNow()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// Left copy: send one "name = value" line to every HOTR connection.
	void LoEmit(const std::string& name, int value)
	{
		const std::string text = name + " = " + std::to_string(value) + "\r";
		for (auto it = lo_clients.begin(); it != lo_clients.end();)
		{
			if (send(*it, text.data(), static_cast<int>(text.size()), 0) != static_cast<int>(text.size()))
			{
				Console.Warning("[Link Outputs] Hook of the Reaper connection lost; waiting for it to reconnect.");
				closesocket(*it);
				it = lo_clients.erase(it);
			}
			else
				++it;
		}
	}

	// A signal of this copy's own player: P1_ on the left copy, passed to the left copy on the right.
	void LoLocal(const char* name, int value)
	{
		if (lo_role == 1)
			LoEmit(std::string("P1_") + name, value);
		else if (lo_udp != INVALID_SOCKET)
		{
			const std::string text = std::string(name) + "=" + std::to_string(value);
			sendto(lo_udp, text.data(), static_cast<int>(text.size()), 0, reinterpret_cast<const sockaddr*>(&lo_left_addr), sizeof(lo_left_addr));
		}
	}

	int LoRead(u32 offset)
	{
		int value;
		std::memcpy(&value, eeMem->Main + offset, sizeof(value));
		return value;
	}
} // namespace

void LinkOutputs_Stop()
{
	if (lo_profile)
	{
		LoLocal("CtmRecoil", 0);
		LoLocal("Damaged", 0);
		if (lo_profile->impacts)
			LoLocal("Impact", 0);
		if (lo_role == 1)
		{
			if (!lo_single || lo_profile->p2Ammo)
			{
				LoEmit("P2_CtmRecoil", 0);
				LoEmit("P2_Damaged", 0);
			}
			LoEmit("mame_stop", 1);
		}
	}
	for (SOCKET s : lo_clients)
		closesocket(s);
	lo_clients.clear();
	if (lo_listener != INVALID_SOCKET)
		closesocket(lo_listener);
	if (lo_udp != INVALID_SOCKET)
		closesocket(lo_udp);
	lo_listener = lo_udp = INVALID_SOCKET;
	lo_udp_bound = false;
	lo_retry_at = 0;
	if (lo_wsa)
		WSACleanup();
	lo_wsa = false;
	lo_profile = nullptr;
	lo_jvs_shots = 0;
	lo_jvs_byte1 = 0;
	lo_jvs_byte2 = 0;
	lo_impact_since = -1;
	lo_impact_sent = false;
	lo_recoil = lo_damage = lo_impact = false;
	lo_previous = -1;
	lo_ammo = 0;
	lo_life = -1;
	lo_candidate = -1;
	lo_gap = -1;
	lo_p2_ammo = lo_p2_life = 0;
	lo_p2 = LoSecond{};
	lo_single = false;
}

void LinkOutputs_Start(const std::string& game)
{
	if (lo_profile && game == lo_profile->id)
		return; // already running for this game (settings reloads call this again)
	LinkOutputs_Stop();
	const char* role = std::getenv("TC_LINK_ROLE");
	const bool has_role = role && *role;
	const char* single_env = std::getenv("TC_OUTPUTS_SINGLE");
	const bool single = !has_role && single_env && std::atoi(single_env) == 1;
	if (!has_role && !single)
		return; // outputs are only for the two linked copies, or one copy started by a single player launcher
	if (const char* on = std::getenv("TC_OUTPUTS"); on && std::atoi(on) == 0)
		return;
	lo_role = single ? 1 : ((role[0] == 'l' || role[0] == 'L') ? 1 : 2);
	for (const auto& p : lo_profiles)
		if (game == p.id && (single || !p.p2Ammo))
		{
			lo_profile = &p;
			break;
		}
	if (!lo_profile)
		return;
	lo_single = single;
	lo_name = lo_profile->name;
	if (single && lo_name.size() > 3 && lo_name.compare(lo_name.size() - 3, 3, "_2p") == 0)
		lo_name.resize(lo_name.size() - 3); // single player: the original game name, so the normal HOTR files match

	WSADATA data;
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
	{
		lo_profile = nullptr;
		return;
	}
	lo_wsa = true;

	int base = 47320;
	if (const char* bp = std::getenv("TC_LINK_PORT"); bp && *bp)
		base = std::atoi(bp);
	if (base < 1024 || base > 65000)
		base = 47320;
	int out_port = 8000;
	if (const char* op = std::getenv("TC_OUTPUT_PORT"); op && std::atoi(op) > 0 && std::atoi(op) < 65536)
		out_port = std::atoi(op);

	lo_charge_ms = 0;
	lo_charge_shots = 0;
	if (std::string(lo_profile->id) == "NM00021")
	{
		lo_charge_ms = 400;
		if (const char* c = std::getenv("TC_COBRA_CHARGE_MS"); c && *c)
			lo_charge_ms = std::clamp(std::atoi(c), 0, 5000);
	}

	lo_left_addr = {};
	lo_left_addr.sin_family = AF_INET;
	lo_left_addr.sin_port = htons(static_cast<u16>(base + 20));
	lo_left_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	u_long nonblock = 1;

	if (lo_single)
	{
		// one copy: no second cabinet to listen for
		lo_udp_bound = true;
		lo_out_port = out_port;
		if (LoOpenLeft())
			Console.WriteLn(Color_StrongGreen, "[Link Outputs] %s on 127.0.0.1:%d (single copy).", lo_name.c_str(), out_port);
		else
			Console.Warning("[Link Outputs] Port %d is still in use (an emulator that is closing?); trying again every second.", out_port);
		return;
	}

	lo_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (lo_udp == INVALID_SOCKET)
	{
		LinkOutputs_Stop();
		return;
	}
	ioctlsocket(lo_udp, FIONBIO, &nonblock);

	if (lo_role == 2)
	{
		Console.WriteLn(Color_StrongGreen, "[Link Outputs] %s: right cabinet, player 2 events go to the left copy (UDP %d).", lo_profile->name, base + 20);
		return;
	}

	lo_out_port = out_port;
	lo_udp_port = base + 20;
	if (LoOpenLeft())
		Console.WriteLn(Color_StrongGreen, "[Link Outputs] %s on 127.0.0.1:%d (left cabinet = P1, right cabinet = P2).", lo_profile->name, out_port);
	else
		Console.Warning("[Link Outputs] Port %d is still in use (an emulator that is closing?); trying again every second.", out_port);
}

// Trigger state of this copy's own gun, from the cabinet's switch poll. Used for Cobra's
// charged Psycho-shot: hold the trigger, and the shot fires when it is let go. That shot does
// not use ammo, so the ammo-based recoil misses it; a hold of at least the set time followed
// by a release counts as one more shot.
void LinkOutputs_Trigger(bool down)
{
	if (!lo_profile || lo_charge_ms <= 0)
		return;
	const bool was = lo_trigger_down.exchange(down);
	if (down && !was)
		lo_trigger_since = LoNow();
	else if (!down && was && LoNow() - lo_trigger_since.load() >= lo_charge_ms)
		++lo_charge_shots;
}

void LinkOutputs_JvsOutput(unsigned int byteIndex, unsigned int value)
{
	if (lo_profile && !lo_profile->jvs && byteIndex < 4)
	{
		// Cobra: note what the cabinet's own output lines do, in case one of them is a gun kick
		static unsigned int last[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
		static int logged = 0;
		if (last[byteIndex] != value && logged < 60)
		{
			logged++;
			Console.WriteLn("[Link Outputs] cabinet output %u = %02X", byteIndex, value);
		}
		last[byteIndex] = value;
	}
	if (!lo_profile || !lo_profile->jvs)
		return;
	if (byteIndex == 1)
	{
		const auto old = lo_jvs_byte1.exchange(value);
		const unsigned int mask = lo_profile->recoilMask;
		if ((value & mask) && !(old & mask))
			++lo_jvs_shots;
	}
	else if (byteIndex == 2)
		lo_jvs_byte2 = value;
}

void LinkOutputs_Tick()
{
	if (!lo_profile || !eeMem)
		return;
	const LoProfile* profile = lo_profile;
	const long long now = LoNow();

	if (lo_role == 1 && (lo_listener == INVALID_SOCKET || !lo_udp_bound) && now >= lo_retry_at)
	{
		lo_retry_at = now + 1000;
		if (LoOpenLeft())
			Console.WriteLn(Color_StrongGreen, "[Link Outputs] %s on 127.0.0.1:%d (opened on a later try).", lo_name.c_str(), lo_out_port);
	}
	if (lo_role == 1 && lo_listener != INVALID_SOCKET)
	{
		// new HOTR connections (never blocks the emulation thread)
		for (int n = 0; n < 4; ++n)
		{
			SOCKET s = accept(lo_listener, nullptr, nullptr);
			if (s == INVALID_SOCKET)
				break;
			u_long nonblock = 1;
			BOOL noDelay = TRUE;
			if (lo_clients.size() >= 4 || ioctlsocket(s, FIONBIO, &nonblock) == SOCKET_ERROR)
			{
				closesocket(s);
				continue;
			}
			setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
			std::string hello = "mame_stop = 1\rmame_start = " + lo_name +
								"\rP1_CtmRecoil = 0\rP1_Damaged = 0\rP1_Ammo = " + std::to_string(lo_ammo) + "\rP1_Life = " + std::to_string(std::max(0, lo_life)) + "\r";
			if (!lo_single)
				hello += "P2_CtmRecoil = 0\rP2_Damaged = 0\rP2_Ammo = " + std::to_string(lo_p2_ammo) + "\rP2_Life = " + std::to_string(std::max(0, lo_p2_life)) + "\r";
			else if (profile->p2Ammo)
				hello += "P2_CtmRecoil = 0\rP2_Damaged = 0\rP2_Ammo = " + std::to_string(lo_p2.ammo) + "\rP2_Life = " + std::to_string(std::max(0, lo_p2.life)) + "\r";
			if (profile->impacts)
				hello += lo_single ? "P1_Impact = 0\r" : "P1_Impact = 0\rP2_Impact = 0\r";
			if (send(s, hello.data(), static_cast<int>(hello.size()), 0) == static_cast<int>(hello.size()))
			{
				lo_clients.push_back(s);
				Console.WriteLn(Color_StrongGreen, "[Link Outputs] Hook of the Reaper connected.");
			}
			else
				closesocket(s);
		}
		// player 2 events from the right copy
		for (int n = 0; n < 64 && lo_udp != INVALID_SOCKET; ++n)
		{
			char buf[64];
			const int got = recv(lo_udp, buf, sizeof(buf) - 1, 0);
			if (got <= 0)
				break;
			buf[got] = 0;
			char* eq = std::strchr(buf, '=');
			if (!eq)
				continue;
			*eq = 0;
			const int value = std::atoi(eq + 1);
			if (std::strcmp(buf, "Ammo") == 0)
				lo_p2_ammo = value;
			else if (std::strcmp(buf, "Life") == 0)
				lo_p2_life = value;
			LoEmit(std::string("P2_") + buf, value);
		}
	}

	if (lo_single && profile->p2Ammo)
	{
		// second player in the same copy (Vampire Night), as in the parent emulator
		auto& p2 = lo_p2;
		if (p2.recoil && now >= p2.recoilEnd)
		{
			LoEmit("P2_CtmRecoil", 0);
			p2.recoil = false;
		}
		if (p2.damage && now >= p2.damageEnd)
		{
			LoEmit("P2_Damaged", 0);
			p2.damage = false;
		}
		const int hp2 = LoRead(profile->p2Life);
		if (hp2 < 0 || hp2 > 99)
		{
			p2.life = -1;
			p2.candidate = -1;
		}
		else if (hp2 != p2.candidate)
		{
			p2.candidate = hp2;
			p2.lifeSince = now;
		}
		else if (now - p2.lifeSince >= 50 && hp2 != p2.life)
		{
			const bool hit = p2.life > 0 && hp2 < p2.life;
			p2.life = hp2;
			LoEmit("P2_Life", hp2);
			if (hit)
			{
				if (p2.damage)
					LoEmit("P2_Damaged", 0);
				LoEmit("P2_Damaged", 1);
				p2.damage = true;
				p2.damageEnd = now + 200;
			}
		}
		const int a2 = LoRead(profile->p2Ammo);
		if (a2 < 0 || a2 > profile->maxAmmo)
			p2.previous = -1;
		else
		{
			if (a2 != p2.ammo)
			{
				p2.ammo = a2;
				LoEmit("P2_Ammo", a2);
			}
			if (hp2 <= 0 || hp2 > 99)
				p2.previous = -1;
			else
			{
				if (p2.previous > 0 && a2 == p2.previous - 1)
				{
					if (p2.recoil)
						LoEmit("P2_CtmRecoil", 0);
					LoEmit("P2_CtmRecoil", 1);
					p2.recoil = true;
					p2.recoilEnd = now + 40;
				}
				p2.previous = a2;
			}
		}
	}

	if (lo_recoil && now >= lo_recoil_end)
	{
		LoLocal("CtmRecoil", 0);
		lo_recoil = false;
	}
	if (lo_damage && now >= lo_damage_end)
	{
		LoLocal("Damaged", 0);
		lo_damage = false;
	}
	if (lo_impact && now >= lo_impact_end)
	{
		LoLocal("Impact", 0);
		lo_impact = false;
	}

	const auto fire_recoil = [&]() {
		if (lo_recoil)
			LoLocal("CtmRecoil", 0);
		LoLocal("CtmRecoil", 1);
		lo_recoil = true;
		lo_recoil_end = now + 40;
	};

	if (lo_charge_shots.exchange(0) > 0)
	{
		// Cobra's charged shot, let go: recoil again, but only while this player is in a game
		const int hp = profile->life ? LoRead(profile->life) : 1;
		if (hp > 0 && hp <= 99)
			fire_recoil();
	}

	if (profile->jvs)
	{
		// this cabinet's own gun solenoid output: one recoil per shot of this copy's player
		if (lo_jvs_shots.exchange(0) > 0)
			fire_recoil();
		if (profile->impacts && (lo_jvs_byte2.load() & 0x40))
		{
			if (lo_impact_since < 0)
				lo_impact_since = now;
			if (!lo_impact_sent && now - lo_impact_since >= 200)
			{
				LoLocal("Impact", 1);
				lo_impact = true;
				lo_impact_end = now + 200;
				lo_impact_sent = true;
			}
		}
		else
		{
			lo_impact_since = -1;
			lo_impact_sent = false;
		}
	}

	if (profile->life)
	{
		const int hp = LoRead(profile->life);
		if (hp < 0 || hp > 99)
		{
			lo_life = -1;
			lo_candidate = -1;
		}
		else if (hp != lo_candidate)
		{
			lo_candidate = hp;
			lo_life_since = now;
		}
		else if (now - lo_life_since >= 50 && hp != lo_life)
		{
			const bool hit = lo_life > 0 && hp < lo_life;
			lo_life = hp;
			LoLocal("Life", hp);
			if (hit)
			{
				if (lo_damage)
					LoLocal("Damaged", 0);
				LoLocal("Damaged", 1);
				lo_damage = true;
				lo_damage_end = now + 200;
			}
		}
	}

	// Ammo. The parent emulator trusted the count only while two copies of it agreed, which is
	// only the case for the handgun. Where the layout is known (TC3) the selected weapon's own
	// count is read directly, so it follows weapon changes and every shot.
	int a = LoRead(profile->ammo1);
	int b = LoRead(profile->ammo2);
	if (profile->weapons > 0)
	{
		const int sel = LoRead(profile->ammo2 + profile->weapon_sel);
		bool sane = sel >= 0 && sel < profile->weapons;
		for (int i = 0; sane && i < profile->weapons; i++)
		{
			const int v = LoRead(profile->ammo2 + 4 * i);
			sane = v >= 0 && v <= profile->maxAmmo;
		}
		a = b = sane ? LoRead(profile->ammo2 + 4 * sel) : -1;
	}
	else if (profile->jvs && a != b && now >= lo_ammo_log_at && lo_ammo_logs < 80)
	{
		// layout not known yet (TC4): note the values around the count whenever they change, so
		// the weapon layout can be worked out from the log
		u32 sum = 0;
		for (int off = -0x20; off <= 0x20; off += 4)
			sum = sum * 31 + static_cast<u32>(LoRead(profile->ammo2 + off));
		if (sum != lo_ammo_sum)
		{
			lo_ammo_sum = sum;
			lo_ammo_log_at = now + 400;
			lo_ammo_logs++;
			std::string row;
			for (int off = -0x40; off <= 0x40; off += 4)
				row += std::to_string(LoRead(profile->ammo2 + off)) + " ";
			Console.WriteLn("[Link Outputs] ammo shown %d, handgun count %d, nearby: %s", a, LoRead(profile->ammo2), row.c_str());
		}
	}
	if (a == b && a >= 0 && a <= profile->maxAmmo)
	{
		if (lo_gap >= 0)
		{
			if (now - lo_gap > 100)
				lo_previous = -1;
			lo_gap = -1;
		}
		if (a != lo_ammo)
		{
			lo_ammo = a;
			LoLocal("Ammo", lo_ammo);
		}
		if (profile->p2Ammo && (LoRead(profile->life) <= 0 || LoRead(profile->life) > 99))
		{
			lo_previous = -1; // Vampire Night: this player is not in the game
			return;
		}
		if (!profile->jvs && lo_previous > 0 && a == lo_previous - 1)
			fire_recoil();
		lo_previous = a;
	}
	else
	{
		if (lo_gap < 0)
			lo_gap = now;
		if (a < 0 || a > profile->maxAmmo || b < 0 || b > profile->maxAmmo || now - lo_gap > 100)
			lo_previous = -1;
	}
}
#else
void LinkOutputs_Start(const std::string&) {}
void LinkOutputs_Stop() {}
void LinkOutputs_Tick() {}
void LinkOutputs_JvsOutput(unsigned int, unsigned int) {}
#endif

// ---------------------------------------------------------------------------------------------
// TC mods (NF): optional low latency input for Time Crisis 4 (TC_LOW_LATENCY=1, off by default).
//
// Method and game addresses from Time Crisis 4 Recomp by davidptrssvea (GPL-3.0),
// https://github.com/davidptrssvea/Time-Crisis-4-Recomp (system256/tc4-link/campaign_input.h, LateGun):
// the game copies its pending JVS switches to the gameplay bank once per tick; put the newest
// trigger, pedal and sensor state there just before that copy, and give the game's four aim samples
// the current point, so a shot no longer waits for the JVS round trip and the aim average.
// Only data is written, only during play, and only when the game code matches the known version.
// ---------------------------------------------------------------------------------------------
namespace
{
	bool ll_enabled()
	{
		static const bool on = [] {
			const char* e = std::getenv("TC_LOW_LATENCY");
			return e && std::atoi(e) == 1;
		}();
		return on;
	}
	constexpr u32 LL_RAM = 0x2000000;
	u32 ll_r(u32 a)
	{
		u32 v;
		std::memcpy(&v, eeMem->Main + a, 4);
		return v;
	}
	void ll_w(u32 a, u32 v) { std::memcpy(eeMem->Main + a, &v, 4); }

	std::mutex ll_hist_mutex;
	std::array<std::pair<u16, u16>, 16> ll_hist{};
	u32 ll_hist_n = 0;

	// How the game's aim samples relate to the values our JVS reply sends: 0 same, 1 X mirrored,
	// 2 Y mirrored, 3 both. Found by comparing the game's own samples with what we sent; until it is
	// known (-1) the aim samples are left alone.
	int ll_mode = -1;
	u32 ll_votes[4] = {};
	u32 ll_seen = 0;
	bool ll_aim_gave_up = false;

	u16 ll_tx(int mode, u16 v, bool is_y)
	{
		const bool flip = is_y ? (mode & 2) != 0 : (mode & 1) != 0;
		return flip ? static_cast<u16>(0xFFFF - v) : v;
	}

	bool ll_playing()
	{
		// same test as the recomp: a campaign is running and this section takes shots
		const u32 cs = ll_r(0x5ACD1C);
		if (cs < 0x100000 || cs > LL_RAM - 0x227C)
			return false;
		if (ll_r(cs + 0x21f0) != 0x282470)
			return false;
		const u32 stage = ll_r(cs + 0x2260), area = ll_r(cs + 0x2264), phase = ll_r(cs + 0x2268), part = ll_r(cs + 0x2278);
		const bool playable = stage >= 1 && stage <= 3 && area <= 3 &&
			((area == 0 && stage == 1 && phase == 1 && part != 5) ||
				(area > 0 && (phase == 1 || (stage == 3 && area == 3 && phase == 2))));
		if (!playable)
			return false;
		const bool results = (stage == 1 && area == 0 && phase == 1 && part == 5) ||
			(stage == 1 && area == 3 && phase == 1 && (part == 14 || part == 15)) ||
			(stage == 2 && area == 3 && phase == 1 && (part == 23 || part == 24)) ||
			(stage == 3 && area == 3 && phase == 2 && (part == 36 || part == 37));
		return !results;
	}
} // namespace

void TC4LowLatency_NoteSent(u16 x, u16 y)
{
	if (!ll_enabled())
		return;
	std::lock_guard lock(ll_hist_mutex);
	ll_hist[ll_hist_n++ % ll_hist.size()] = {x, y};
}

void TC4LowLatency_Tick()
{
	if (!ll_enabled() || !eeMem)
		return;
	static u32 prev_bits = 0;
	static bool valid = false, said_on = false;
	bool trigger = false, pedal = false, offscreen = false;
	u16 x = 0, y = 0;
	if (!ACJV_LateGunSample(&trigger, &pedal, &offscreen, &x, &y))
	{
		valid = false;
		return;
	}
	if (ll_r(0x347010) != 0x8c47e12c || ll_r(0x347014) != 0xaca7e11c || ll_r(0x343234) != 0x8ca40038 ||
		ll_r(0xc1dfd4) != 1 || !ll_playing())
	{
		valid = false;
		return;
	}
	if (!said_on)
	{
		said_on = true;
		Console.WriteLn(Color_StrongGreen, "[TC4 Low Latency] On: game version recognised, trigger and pedal are sampled late.");
	}

	constexpr u32 mask = 0x0c80;
	const u32 now = (trigger ? 0x800u : 0u) | (offscreen ? 0x400u : 0u) | (pedal ? 0x80u : 0u);
	const u32 prev = valid ? prev_bits : (ll_r(0xc1e11c) & mask);
	auto merge = [&](u32 addr, u32 bits) { ll_w(addr, (ll_r(addr) & ~mask) | bits); };
	merge(0xc1e128, now & ~prev);
	merge(0xc1e12c, now);
	merge(0xc1e130, prev);
	merge(0xc1e134, prev & ~now);
	prev_bits = now;
	valid = true;

	if (offscreen)
		return;

	if (ll_mode < 0)
	{
		if (ll_aim_gave_up)
			return;
		// learn the coordinate form from the game's own samples before touching them
		std::lock_guard lock(ll_hist_mutex);
		const u32 count = std::min<u32>(ll_hist_n, static_cast<u32>(ll_hist.size()));
		for (u32 i = 0; i < 4; i++)
		{
			const int bx = static_cast<int>(ll_r(0xc1e008 + i * 8)), by = static_cast<int>(ll_r(0xc1e00c + i * 8));
			for (u32 h = 0; h < count; h++)
			{
				const auto [hx, hy] = ll_hist[h];
				if (hx < 0x400 || hx > 0xFBFF || hy < 0x400 || hy > 0xFBFF)
					continue;
				if (std::abs(static_cast<int>(hx) - 0x7FFF) < 0x200 || std::abs(static_cast<int>(hy) - 0x7FFF) < 0x200)
					continue; // near the centre the mirrored forms look alike
				for (int m = 0; m < 4; m++)
					if (std::abs(bx - static_cast<int>(ll_tx(m, hx, false))) <= 1 && std::abs(by - static_cast<int>(ll_tx(m, hy, true))) <= 1)
						ll_votes[m]++;
			}
		}
		ll_seen++;
		int best = 0;
		u32 total = 0;
		for (int m = 0; m < 4; m++)
		{
			total += ll_votes[m];
			if (ll_votes[m] > ll_votes[best])
				best = m;
		}
		if (ll_votes[best] >= 200 && ll_votes[best] * 10 >= total * 9)
		{
			ll_mode = best;
			Console.WriteLn(Color_StrongGreen, "[TC4 Low Latency] Aim samples matched (form %d); aim is now sampled late too.", best);
		}
		else if (ll_seen == 1800)
		{
			ll_aim_gave_up = true;
			Console.Warning("[TC4 Low Latency] Aim samples did not match what was sent (votes %u %u %u %u); aim left as the game does it.",
				ll_votes[0], ll_votes[1], ll_votes[2], ll_votes[3]);
		}
		return;
	}

	const u32 px = ll_tx(ll_mode, x, false), py = ll_tx(ll_mode, y, true);
	for (u32 i = 0; i < 4; i++)
	{
		ll_w(0xc1e008 + i * 8, px);
		ll_w(0xc1e00c + i * 8, py);
	}
}

// ---------------------------------------------------------------------------------------------
// TC mods (NF): optional low latency input for Vampire Night (TC_LOW_LATENCY=1, off by default).
//
// Method and game addresses from Vampire Night Recomp by davidptrssvea,
// https://github.com/davidptrssvea/Vampire-Night-Recomp (patches/ps2recomp.patch, lateGuns):
// when the game enters its shot routine (0x1a0370, VPN3 Ver.B), give both guns' position and
// trigger edge their newest values, so a shot does not wait for the JVS round trip.
// A gun's position is only replaced when the value the game holds is one this emulator sent a
// moment ago, so nothing is written unless the game's data is in the expected form.
// ---------------------------------------------------------------------------------------------
std::atomic<bool> g_tc4_wide_hud{false};
std::atomic<int> g_tc4_hud_mode{0};
std::atomic<bool> g_tc4_chapter_skip{false};
std::atomic<u64> g_tc4_tick{0}, g_tc4_cam_frame{0}, g_tc4_epoch{0};
std::atomic<bool> g_tc4_wide_req{false};
std::atomic<bool> g_tc_hd_hud{false};
std::atomic<bool> g_tc3_wide{false};
std::atomic<bool> g_cbr_probe{false};
std::atomic<bool> g_cbr_wide_req{false};
std::atomic<bool> g_tc3_field_fix{false}; // Time Crisis 3 option: steadier picture (see GSState.cpp)
std::atomic<u64> g_cbr_shot_tick{0};
std::atomic<float> g_cbr_shot_x{0.5f}, g_cbr_shot_y{0.5f};
u32 g_tc_ee_hooks[TC_EE_HOOK_MAX] = {};
u32 g_tc_ee_hook_count = 0;
static bool vn_late_on = false;
static bool vn_cal_on = false;
static void TcEeHookAdd(u32 pc)
{
	for (u32 i = 0; i < g_tc_ee_hook_count; i++)
		if (g_tc_ee_hooks[i] == pc)
			return;
	if (g_tc_ee_hook_count < TC_EE_HOOK_MAX)
		g_tc_ee_hooks[g_tc_ee_hook_count++] = pc;
}

namespace
{
	std::mutex vn_hist_mutex;
	std::array<std::array<std::pair<u16, u16>, 12>, 2> vn_hist{};
	u32 vn_hist_n[2] = {};
	u32 vn_calls = 0, vn_applied = 0, vn_unmatched = 0;
	bool vn_reported = false;
} // namespace

void TcMods_GameStart(const char* gameid);

void TcLowLatency_GameStart(const char* gameid)
{
	g_tc_ee_hook_count = 0;
	vn_late_on = false;
	TcMods_GameStart(gameid);
	vn_cal_on = false;
	if (gameid && std::strcmp(gameid, "NM00003") == 0)
	{
		const char* cal = std::getenv("TC_VN_GUN_CAL");
		const char* range = std::getenv("TC_VN_GUN_RANGE");
		const bool keep_game = cal && (cal[0] == 'g' || cal[0] == 'G');
		const bool camera = range && (range[0] == 'c' || range[0] == 'C');
		if (!keep_game && !camera)
		{
			vn_cal_on = true;
			TcEeHookAdd(0x1a0770);
		}
	}
	if (!ll_enabled() || !gameid)
		return;
	if (std::strcmp(gameid, "NM00003") == 0)
	{
		vn_late_on = true;
		TcEeHookAdd(0x1a0370);
		Console.WriteLn(Color_StrongGreen, "[VN Low Latency] Option is on; waiting for the game's shot routine.");
	}
}

void VnLate_NoteSent(u32 player, u16 x, u16 y)
{
	if (!vn_late_on || player >= 2)
		return;
	std::lock_guard lock(vn_hist_mutex);
	vn_hist[player][vn_hist_n[player]++ % vn_hist[player].size()] = {x, y};
}

// Vampire Night keeps a five-point gun calibration (centre and four corner targets) in its saved
// data and bends every gun reading through it (GunMgrClass::adjustVal_cz, 0x1a0770). This emulator
// sends the gun position as an exact fraction of the picture, so the right calibration is known:
// the targets sit at 230/320 and 140/224 of the way from the centre. Put those exact values in
// place of the saved ones each time the game is about to use them, so the aim is the same on any
// setup and does not depend on how well somebody shot the targets. Which corner is which is taken
// from the saved data itself; if that does not look like a calibration, nothing is changed.
// TC_VN_GUN_CAL=game keeps the game's own saved calibration.
static void VnCalHook()
{
	static bool told[2] = {};
	if (!eeMem || ll_r(0x1a0770) != 0x27bdffb0)
		return;
	const u32 gun = cpuRegs.GPR.n.a1.UL[0] & 0x1FFFFFFFu;
	if (gun < 0x100000u || gun > LL_RAM - 0x60u)
		return;
	auto rf = [&](u32 o) { float f; std::memcpy(&f, eeMem->Main + gun + o, 4); return f; };
	auto wr = [&](u32 o, float f) { std::memcpy(eeMem->Main + gun + o, &f, 4); };
	const float cx = rf(0x10), cy = rf(0x14);
	float px[4], py[4];
	u32 seen = 0;
	for (u32 i = 0; i < 4; i++)
	{
		px[i] = rf(0x18 + i * 8);
		py[i] = rf(0x1c + i * 8);
		if (!std::isfinite(px[i]) || !std::isfinite(py[i]) || px[i] == cx || py[i] == cy)
			return;
		seen |= 1u << ((px[i] > cx ? 1 : 0) | (py[i] > cy ? 2 : 0));
	}
	if (!std::isfinite(cx) || !std::isfinite(cy) || seen != 0xF)
		return; // the four corners must lie in four different directions from the centre
	constexpr float mid = 32767.5f, lo_x = 65535.f * (0.5f - 115.f / 320.f), hi_x = 65535.f * (0.5f + 115.f / 320.f);
	constexpr float lo_y = 65535.f * (0.5f - 70.f / 224.f), hi_y = 65535.f * (0.5f + 70.f / 224.f);
	float nx[4], ny[4];
	bool same = (cx == mid && cy == mid);
	for (u32 i = 0; i < 4; i++)
	{
		nx[i] = px[i] > cx ? hi_x : lo_x;
		ny[i] = py[i] > cy ? hi_y : lo_y;
		same = same && nx[i] == px[i] && ny[i] == py[i];
	}
	if (same)
		return;
	const u32 pl = (gun == 0x425dd0u + 96u) ? 1 : 0;
	if (!told[pl])
	{
		told[pl] = true;
		Console.WriteLn(Color_StrongGreen, "[VN Gun] Player %u: exact calibration put in place of the saved one. Saved was centre %.0f,%.0f corners %.0f,%.0f %.0f,%.0f %.0f,%.0f %.0f,%.0f; exact is centre %.0f,%.0f x %.0f/%.0f y %.0f/%.0f.",
			pl + 1, cx, cy, px[0], py[0], px[1], py[1], px[2], py[2], px[3], py[3], mid, mid, lo_x, hi_x, lo_y, hi_y);
	}
	wr(0x10, mid);
	wr(0x14, mid);
	for (u32 i = 0; i < 4; i++)
	{
		wr(0x18 + i * 8, nx[i]);
		wr(0x1c + i * 8, ny[i]);
		// the point half way to the next corner, which the game keeps beside the corners
		const u32 j = (i + 1) & 3;
		wr(0x38 + i * 8, (nx[i] + nx[j]) * 0.5f);
		wr(0x3c + i * 8, (ny[i] + ny[j]) * 0.5f);
	}
	wr(0x58, 0.5f);
	wr(0x5c, 0.5f);
}

static void VnLateHook()
{
	static bool was[2] = {};
	if (!eeMem)
		return;
	const u32 base = cpuRegs.GPR.n.a0.UL[0];
	if (base != 0x425dd0 || ll_r(0x1a0370) != 0x27bdff90 || (ll_r(0x3cc264) & 0xFFFF) != 6)
	{
		was[0] = was[1] = false;
		return;
	}
	vn_calls++;
	for (u32 i = 0; i < 2; i++)
	{
		bool down = false;
		u16 x = 0, y = 0;
		if (eeMem->Main[0x423916 + i * 22] != 1 || !ACJV_LateGunSampleVN(i, &down, &x, &y))
		{
			was[i] = false;
			continue;
		}
		const u32 addr = base + 96 * i, sw = 0x3cc784 + 16 * i;
		u16 cx, cy, edges;
		std::memcpy(&cx, eeMem->Main + addr, 2);
		std::memcpy(&cy, eeMem->Main + addr + 2, 2);
		bool ours = false;
		{
			std::lock_guard lock(vn_hist_mutex);
			const u32 count = std::min<u32>(vn_hist_n[i], static_cast<u32>(vn_hist[i].size()));
			for (u32 h = 0; h < count && !ours; h++)
				ours = vn_hist[i][h].first == cx && vn_hist[i][h].second == cy;
		}
		if (!ours)
		{
			vn_unmatched++;
			was[i] = down;
			continue;
		}
		std::memcpy(&edges, eeMem->Main + sw, 2);
		edges = static_cast<u16>((edges & ~0x200u) | ((down && !was[i]) ? 0x200u : 0u));
		was[i] = down;
		std::memcpy(eeMem->Main + sw, &edges, 2);
		std::memcpy(eeMem->Main + addr, &x, 2);
		std::memcpy(eeMem->Main + addr + 2, &y, 2);
		vn_applied++;
	}
	if (!vn_reported && vn_calls >= 600)
	{
		vn_reported = true;
		if (vn_applied > vn_unmatched * 4)
			Console.WriteLn(Color_StrongGreen, "[VN Low Latency] On: aim and trigger are sampled late (%u applied, %u skipped).", vn_applied, vn_unmatched);
		else
			Console.Warning("[VN Low Latency] The game's gun data is not in the expected form (%u applied, %u skipped); mostly left as the game does it.", vn_applied, vn_unmatched);
	}
}

// ---------------------------------------------------------------------------------------------
// TC mods (NF): optional extras. Every one is off unless a launcher sets its environment variable.
//   TC_INF_AMMO=1         ammo does not run out (all four games)
//   TC_INF_LIVES=1        Vampire Night: lives are topped up
//   TC_VN_EXTRA_OUTPUTS=1 Vampire Night: P1_/P2_ Reload and Death output pulses
//   TC_PEDAL_REVERSE=1    Time Crisis 4: press the pedal to hide (during play only)
//   TC_NEXT_WEAPON_KEY=k  Time Crisis 4: key that selects the next weapon
//   TC4_CHAPTER=1..10     Time Crisis 4: start from this chapter (linked copies: give both the same)
// The Time Crisis 4 next-weapon, ammo refill and chapter code and the Vampire Night ammo/lives
// values follow Time Crisis 4 Recomp and Vampire Night Recomp by davidptrssvea (GPL-3.0).
// ---------------------------------------------------------------------------------------------
namespace
{
	enum class ModGame { None, TC3, TC4, Cobra, VN };
	ModGame mg = ModGame::None;
	const LoProfile* mods_profile = nullptr;
	bool mods_inf_ammo = false, mods_inf_lives = false, mods_vn_extra = false, mods_pedal_rev = false;
	int mods_next_vk = 0, mods_chapter = 0;
	bool mods_chapter_old = false; // TC_WIDE_TEST 512: the earlier way (play into the prologue unseen, then jump)
	int mods_card_vk = 0; // Cobra: key that puts this cabinet's player card into the card reader
	std::string mods_card_name;
	bool mods_card_shoot = false; // Cobra: shooting YES at the card question inserts the card (TC_CARD_SHOOT=0 turns it off)
	int mods_held[4] = {-1, -1, -1, -1};
	bool mods_restored[2] = {};

	bool mods_env(const char* name)
	{
		const char* e = std::getenv(name);
		return e && std::atoi(e) == 1;
	}
	bool tc4_code_ok()
	{
		return ll_r(0x347010) == 0x8c47e12c && ll_r(0x347014) == 0xaca7e11c && ll_r(0x343234) == 0x8ca40038;
	}
	bool vn_code_ok() { return ll_r(0x1a0370) == 0x27bdff90; }
	u8 vn_screen_mode = 0; // check-up: the game's screen mode as last read
	bool vn_playing() { return (ll_r(0x3cc264) & 0xFFFF) == 6; }
	// ---- Vampire Night start chapter (TC_VN_CHAPTER=1..6) ----
	// After the Vampire Night PC port's practice start by davidptrssvea (GPL-3.0; its ps2_runtime changes):
	// when a game is set up (the call at 0x79950C into 0x799D70), the chapter number the game keeps at
	// gp-0x7334 is set to the chosen one, and the game carries on from there by itself.
	// (NF) The port does this once and then leaves; an arcade game goes on to further games and may run its
	// demo first, so here the choice is made again for each new game: after it has been used it rests until
	// the game has left play (its mode word at 0x3cc264 is 6 during a game), with ten seconds to get there.
	int mods_vn_chapter = 0;
	bool vn_ch_armed = true;
	u32 vn_ch_wait = 0, vn_ch_said = 0;
	void VnChapterHook()
	{
		if (!mods_vn_chapter || !vn_code_ok())
			return;
		const u32 ra = cpuRegs.GPR.n.ra.UL[0];
		const u32 gp = cpuRegs.GPR.n.gp.UL[0] & 0x1FFFFFFFu;
		const bool site = ra == 0x799514u && ll_r(0x79950C) == 0x0C1E675Cu; // jal 0x799D70
		const bool ok = site && gp >= 0x107334u && gp - 0x7334u < LL_RAM;
		if (vn_ch_said < 40)
		{
			vn_ch_said++;
			Console.WriteLn("[TC Mods] Vampire Night game set-up: caller=%08x call_ok=%d mode=%u chapter_now=%u ready=%d -> %s",
				ra - 8, site ? 1 : 0, static_cast<unsigned>(ll_r(0x3cc264) & 0xFFFF), ok ? static_cast<unsigned>(eeMem->Main[gp - 0x7334u]) + 1u : 0u,
				vn_ch_armed ? 1 : 0, (ok && vn_ch_armed) ? "chapter set" : "left alone");
		}
		if (!ok || !vn_ch_armed)
			return;
		eeMem->Main[gp - 0x7334u] = static_cast<u8>(mods_vn_chapter - 1);
		vn_ch_armed = false;
		vn_ch_wait = 600;
	}
	// GameScreenMgr -> mode: 2 (and 4, blinking) is normal play with the gauges on screen
	bool vn_hud_shown()
	{
		const u32 mgr = ll_r(0x207790) & 0x1FFFFFFFu;
		if (mgr < 0x100000u || mgr > LL_RAM - 8)
			return false;
		const u8 mode = eeMem->Main[mgr + 4];
		vn_screen_mode = mode;
		// exactly the life display's own test: mode 2, or mode 4 with bit 0x40 of the game's flag word set
		// (mode 4 without it is a story scene: bars on, gauges off)
		return mode == 2 || (mode == 4 && (ll_r(0x207760) & 0x40));
	}
	bool vn_active(u32 seat) { return eeMem->Main[0x423916 + seat * 22] == 1; }

	// ---- Time Crisis 4 chapter select (solo path of the recomp's tc4chapter) ----
	struct Tc4Chapter { u32 stage, area, phase, part, group, pair, end; };
	constexpr Tc4Chapter tc4_chapters[] = {
		{0x1, 0x1, 0x1, 0x7, 0x12e, 0x72aef, 0x42b174},
		{0x1, 0x2, 0x1, 0x9, 0x12f, 0x72b07, 0x42b210},
		{0x1, 0x3, 0x1, 0xc, 0x130, 0x72b29, 0x42b2c8},
		{0x2, 0x1, 0x1, 0x11, 0x132, 0x72b4b, 0x42b3a8},
		{0x2, 0x2, 0x1, 0x13, 0x133, 0x72b5d, 0x42b44c},
		{0x2, 0x3, 0x1, 0x15, 0x134, 0x72b77, 0x42b4f0},
		{0x3, 0x1, 0x1, 0x1a, 0x136, 0x72b9d, 0x42b5c8},
		{0x3, 0x2, 0x1, 0x1d, 0x137, 0x72bb9, 0x42b678},
		{0x3, 0x3, 0x1, 0x20, 0x138, 0x72bdb, 0x42b730},
		{0x3, 0x3, 0x2, 0x22, 0x138, 0x72bd9, 0x42b788},
	};
	constexpr u32 tc4_first_cmd = 0x42b090, tc4_cmd_bytes = 0x42b7a4 - tc4_first_cmd;
	struct Tc4ChapterSession
	{
		u8 original[tc4_cmd_bytes] = {}, startup[tc4_cmd_bytes] = {};
		u32 active = 0, task = 0, changing = 0;
		bool available = false, replaced = false;
	};
	Tc4ChapterSession tc4_cs;

	void tc4_restore_pair()
	{
		for (u32 i = 0; i < 2; ++i)
		{
			ll_w(0x42c69c + i * 0x50, 0x72b07 + i);
			ll_w(0x42c728 + i * 4, 0x72b07 + i);
		}
	}

	// Returns 0 = nothing to do here, -2 = prologue still loading, -1 = prologue waiting for a choice,
	// 1..10 = chapter being played. A request of 1..10 is only acted on at the game's own play barrier.
	int tc4_chapter(u32 frame, int request)
	{
		u8* ram = eeMem->Main;
		Tc4ChapterSession& session = tc4_cs;
		const u32 c = ll_r(0x5acd1c);
		if (c != session.active)
		{
			if (session.replaced)
			{
				std::memcpy(ram + tc4_first_cmd, session.startup, tc4_cmd_bytes);
				tc4_restore_pair();
			}
			session = Tc4ChapterSession{};
			session.active = c;
		}
		if (c < 0x100000 || c > LL_RAM - 0x2280 || ll_r(c + 0x21f0) != 0x282470)
			return 0;
		const u32 stage = ll_r(c + 0x2260), area = ll_r(c + 0x2264), phase = ll_r(c + 0x2268);
		const bool intro = stage == 1 && area == 0 && phase <= 1 && ll_r(c + 0x2278) <= 4;
		if (!intro && (stage < 1 || stage > 3 || area < 1 || area > 3 || !(phase == 1 || (stage == 3 && area == 3 && phase == 2))))
			return 0;
		const u32 current = phase == 2 ? 10 : (stage - 1) * 3 + area;
		auto campaign = [&](u32 p) {
			return p <= LL_RAM - 0x120 && ll_r(p + 8) == 0x57db58 && ll_r(p + 12) == 0x42ad7c && ll_r(p + 32) == p + 36 && (ll_r(p + 0x110) & 0xffff) == 0x128;
		};
		if (!session.task || !campaign(session.task))
		{
			u32 t = 0xe4b2d0;
			if (!campaign(t))
			{
				if (frame % 30)
					return 0;
				for (t = 0xc00000; t < 0x1000000 && !campaign(t); t += 16)
				{
				}
				if (t == 0x1000000)
					return 0;
			}
			if (!session.task)
			{
				std::memcpy(session.startup, ram + tc4_first_cmd, tc4_cmd_bytes);
				std::memcpy(session.original, session.startup, tc4_cmd_bytes);
				u32 hash = 2166136261u;
				for (u32 i = 0; i < tc4_cmd_bytes; ++i)
					hash = (hash ^ session.original[i]) * 16777619u;
				session.available = hash == 0xe3bdf09bu;
			}
			session.task = t;
		}
		const u32 t = session.task;
		if (!session.available)
			return 0;
		if (intro)
		{
			if (session.changing)
				return 0;
			if (phase != 1 || ll_r(c + 0x2278) != 4 || ll_r(t + 16) != 0x42beac || ll_r(t + 36) != 0x42beac ||
				ll_r(t + 48) != 0x42bd4c || ll_r(t + 44) != 0x42b0d4)
				return -2;
			if (request < 1 || request > 10)
				return -1;
		}
		else if (ll_r(t + 16) != 0x42beac || ll_r(t + 36) != 0x42beac || ll_r(t + 48) != 0x42bd4c ||
				 ll_r(t + 44) != (current == 10 ? 0x42b7b0 : tc4_chapters[current - 1].end + 28))
			return 0;
		if (session.changing)
		{
			if (current != session.changing || ll_r(c + 0x2278) != tc4_chapters[current - 1].part + 1)
				return 0;
			std::memcpy(ram + tc4_first_cmd, session.original, tc4_cmd_bytes);
			tc4_restore_pair();
			session.changing = 0;
			Console.WriteLn(Color_StrongGreen, "[TC4 Chapter] Chapter %u loaded.", current);
		}
		if (request < 1 || request > 10)
			return static_cast<int>(current);
		const Tc4Chapter& ch = tc4_chapters[request - 1];
		const u32 sn = ch.stage, an = ch.area, zn = ch.phase;
		const u32 script[] = {
			0x40003, 0x186, sn, an, zn,
			0xf3d, 0x5282d, 0xf3d, 0x5282a,
			0x59, 0x80000 + ch.group, 0x58 + ((sn - 1) << 16), 0xffff0058,
			0xf3d, 0x52831, 0x40003, 0x180, sn, an, zn,
			0xf3d, 0x5282a, 0x20003, 0x94, 0xffffffff};
		const u32 bytes = sizeof(script) - (zn == 2 ? 0 : 20);
		const u32 start = (zn == 2 ? 0x42b7a4 : ch.end) - bytes;
		std::memcpy(ram + tc4_first_cmd, session.original, tc4_cmd_bytes);
		std::memcpy(ram + start, script, bytes);
		for (u32 i = 0; i < 2; ++i)
		{
			const u32 player = c + 0x280 + 0xf90 * i;
			ll_w(0x42c69c + i * 0x50, ch.pair + i);
			ll_w(0x42c728 + i * 4, ch.pair + i);
			ll_w(player + 0xf78, (ll_r(player + 0xf78) & 0xffff0000) | (0x2b01 + i));
			ll_w(player + 0xf38, (ll_r(player + 0xf38) & ~0x80060003u) | 0x48000);
		}
		ll_w(t + 44, start);
		ll_w(c + 0x2278, ch.part - 1);
		session.changing = static_cast<u32>(request);
		session.replaced = true;
		Console.WriteLn(Color_StrongGreen, "[TC4 Chapter] Switching from %u to chapter %d.", current, request);
		return 0;
	}

	// Start straight on a chosen chapter: the Time Crisis 4 PC port's launcher method (its
	// system256/tc4-link/chapters.py, GPL-3.0), done in memory once the game's data is loaded and long
	// before a game is started. The campaign script's opening jump is pointed at a copy of the game's own
	// short loading sequence, placed so that it runs straight into the chosen chapter's play command; the
	// tutorial, prologue and opening scenes are never started. Returns true once the script is changed.
	bool tc4_start_patch(int index)
	{
		u8* ram = eeMem->Main;
		u32 hash = 2166136261u;
		for (u32 i = 0; i < tc4_cmd_bytes; ++i)
			hash = (hash ^ ram[tc4_first_cmd + i]) * 16777619u;
		if (hash != 0xe3bdf09bu) // not the untouched script (not loaded yet, another version, or already changed)
			return false;
		const Tc4Chapter& ch = tc4_chapters[index - 1];
		u32 end = ch.end;
		if (ll_r(end - 12) != ch.stage || ll_r(end - 8) != ch.area || ll_r(end - 4) != ch.phase ||
			ll_r(0x42bb7c) != 0x58 || ll_r(0x435434) != 0x8012d || ll_r(0x434f88) != 0x72adf)
			return false;
		u32 entry[24];
		u32 words = 19;
		std::memcpy(entry, ram + 0x42b1c4, 76);
		if (ch.phase == 2)
		{
			// the final battle normally starts inside the area before it: take the play command along
			std::memcpy(entry + 19, ram + 0x42b210, 20);
			words = 24;
			end = 0x42b7a4;
		}
		entry[4] = ch.stage, entry[5] = ch.area, entry[6] = 0;
		entry[9] = ch.stage, entry[10] = ch.area, entry[11] = ch.phase;
		entry[16] = ch.stage, entry[17] = ch.area, entry[18] = ch.phase;
		u32 begin = end - words * 4;
		std::memcpy(ram + begin, entry, words * 4);
		for (u32 i = 0; i < ch.part; ++i)
		{
			begin -= 8;
			ll_w(begin, 0x29);
			ll_w(begin + 4, 0x57);
		}
		const u16 jump = static_cast<u16>((begin - 0x42ae34) / 4);
		std::memcpy(ram + 0x42ae16, &jump, 2);
		ll_w(0x42bb7c, ((ch.stage - 1) << 16) | 0x58);
		ll_w(0x435434, 0x80000 + ch.group);
		ll_w(0x434f88, ch.pair);
		ll_w(0x434f8c, ch.pair + 1);
		ll_w(0x434f90, ch.pair);
		ll_w(0x434f94, ch.pair + 1);
		return true;
	}

	// ---- Time Crisis 3 start chapter (TC3_CHAPTER=1..10, single player) ----
	// The start-up half of the Time Crisis 3 PC port's chapter select (its dev/chapters.cpp, GPL-3.0). The
	// campaign is a script the game interprets; its opening jumps are pointed at the chosen stage and area
	// in memory before a game is started, and put back once that chapter's first play point is reached so
	// the rest of the campaign runs as normal. The port's addresses are for the TST2 card; on this card
	// (TST3) the script sits 0xa00 lower and the game's working data 0xc00 lower.
	struct Tc3Area { u32 entry, next, part, scene; };
	constexpr Tc3Area tc3_areas[] = {
		{0x2ce3e0, 0x7125e, 0x0, 0x710ad}, {0x2ce4c4, 0x71262, 0x1, 0x710cb}, {0x2ce630, 0x71266, 0x3, 0x710e5},
		{0x2ce790, 0x7126c, 0x6, 0x720cc}, {0x2ce874, 0x71270, 0x7, 0x71111}, {0x2ce958, 0x71272, 0x8, 0x7113b},
		{0x2ceb40, 0x7127a, 0xc, 0x71161}, {0x2cecec, 0x71280, 0xf, 0x7118e}, {0x2cedd0, 0x71284, 0x10, 0x711a0},
		{0x2cedd0, 0x71284, 0x10, 0x711aa}};
	constexpr u32 TC3_BIAS = 0xa00, TC3_DATA = 0xc00;
	int mods_tc3_chapter = 0;
	struct Tc3ChapterState
	{
		bool initialized = false;
		int changing = 0;
		u32 idle = 0;
		std::vector<std::pair<u32, u32>> undo;
	} tc3_ch;
	void tc3_ch_patch(u32 at, u32 v)
	{
		tc3_ch.undo.emplace_back(at, ll_r(at));
		ll_w(at, v);
	}
	void tc3_ch_jump(u32 at, u32 to) { tc3_ch_patch(at - TC3_BIAS, 0xf18u | ((to - at - 4u) << 14)); }
	void tc3_ch_prepare(int c)
	{
		const Tc3Area& a = tc3_areas[c - 1];
		const u32 stage = std::min(3, 1 + (c - 1) / 3), area = 1 + (std::min(c, 9) - 1) % 3;
		const u32 group = 0x80fe0 + std::min(c, 9) - 1 + (stage == 3 ? 1 : 0);
		if (c == 10)
			for (u32 j = 0; j < 2; ++j)
				tc3_ch_patch(0x2d20c4 + 0x44 * j - TC3_BIAS, a.scene + j);
		if (c == 1)
		{
			// straight to the first fight, past the opening film
			tc3_ch_jump(0x2ce35c, 0x2ce36c);
			tc3_ch_jump(0x2ce37c, 0x2ce38c);
			for (u32 j = 0; j < 4; ++j)
				tc3_ch_patch(0x2c9450 + 4 * j - TC3_BIAS, 0x71254 + (j & 1));
		}
		if (stage > 1)
		{
			tc3_ch_jump(0x2ce140, stage == 2 ? 0x2ce1d4 : 0x2ce28c);
			tc3_ch_jump(0x2ce320, stage == 2 ? 0x2ce6e4 : 0x2cea94);
			for (u32 j = 0; j < 4; ++j)
				tc3_ch_patch(0x2c9450 + 4 * j - TC3_BIAS, 0x71245 + 2 * (stage - 1) + (j & 1));
		}
		if (area > 1)
		{
			constexpr u32 pairs[] = {0x2c9468, 0x2c9558, 0x2c9660};
			constexpr u32 keys[] = {0x2cf918, 0x2d0940, 0x2d1a5c};
			constexpr u32 groups[] = {0x2ce398, 0x2ce744, 0x2ceaf4};
			tc3_ch_jump(tc3_areas[3 * (stage - 1)].entry - 44, a.entry - 44);
			for (u32 j = 0; j < 4; ++j)
				tc3_ch_patch(pairs[stage - 1] + 4 * j - TC3_BIAS, a.next + (j & 1));
			const u32 key = keys[stage - 1] - TC3_BIAS;
			for (u32 j = 0; j < 2; ++j)
			{
				tc3_ch_patch(key + 0x44 * j, a.next + j);
				tc3_ch_patch(key + 0x74 + 4 * j, a.next + j);
			}
			tc3_ch_patch(key + 0x88, a.part);
			tc3_ch_patch(groups[stage - 1] - TC3_BIAS, group);
		}
		tc3_ch.changing = c;
	}
	void tc3_chapter_tick(u32 frame)
	{
		Tc3ChapterState& st = tc3_ch;
		if (!st.initialized)
		{
			if (frame < 90 || ll_r(0x2ce320 - TC3_BIAS) != 0x40003 || ll_r(0x2ce324 - TC3_BIAS) != 0xcf ||
				ll_r(0x2cfad4 - TC3_BIAS) != 0x711bf || ll_r(0x2cf1f0 - TC3_BIAS) != 0xfffc08abu || ll_r(0x2d20c4 - TC3_BIAS) != 0x711a0)
				return;
			st.initialized = true;
			tc3_ch_prepare(mods_tc3_chapter);
			Console.WriteLn(Color_StrongGreen, "[TC3 Chapter] The game will start on chapter %d.", mods_tc3_chapter);
		}
		const u32 t = 0x16c87a0 - TC3_DATA, local = 0x187d140 - TC3_DATA;
		const u32 pc = ll_r(t + 16) + TC3_BIAS, ret = ll_r(t + 52) + TC3_BIAS, flags = ll_r(0x1df5674 - TC3_DATA);
		const u32 at = ll_r(local + 0x820);
		const u32 scene = (at >= 0x100000u && at <= 0x1fffffcu) ? ll_r(at) : 0u;
		// The shared event slots remember encounters already started; drop the idle ones while the
		// cameras are on the loading bridge, or the chapter's first wave is skipped.
		if (st.changing && scene == tc3_areas[st.changing - 1].next)
			for (u32 slot = 0x187f420 - TC3_DATA; slot < 0x187f440 - TC3_DATA; slot += 8)
			{
				const u32 code = ll_r(slot);
				if (code >= 0x187f780 - TC3_DATA && code < 0x18fc780 - TC3_DATA && !ll_r(slot + 4))
					ll_w(slot, 0);
			}
		const bool task = ll_r(t + 12) == 0x2cdd70 - TC3_BIAS && ll_r(t + 36) == t + 40 && ll_r(t + 40) == ll_r(t + 16) && ll_r(t + 48) == 0x2cdde8 - TC3_BIAS;
		if (!task)
		{
			// no campaign running: after a while (game over, back at the title) set the start up again
			if (!st.changing && ++st.idle == 600)
			{
				tc3_ch_prepare(mods_tc3_chapter);
				Console.WriteLn(Color_StrongGreen, "[TC3 Chapter] Ready again: the next game starts on chapter %d.", mods_tc3_chapter);
			}
			return;
		}
		st.idle = 0;
		const bool first = pc == 0x2cf390 && ll_r(t + 60) == 0x2cf00c - TC3_BIAS;
		const bool regular = pc == 0x2cf1f0 && ll_r(t + 56) == 0x2cf274 - TC3_BIAS;
		if (!(flags & 0x100) || (flags & 0xc000) || (!regular && !first))
			return;
		int current = 0;
		for (int i = 0; i < 9; ++i)
		{
			const bool split = i == 1 || i == 5 || i == 6;
			if (ret == tc3_areas[i].entry + 60 && split == first)
				current = i + 1;
		}
		if (regular)
		{
			if (ret == 0x2ce588)
				current = 2;
			if (ret == 0x2cea1c)
				current = 6;
			if (ret == 0x2cec04)
				current = 7;
		}
		if (!current)
			return;
		if (current == 9 && ((scene >= 0x711aa && scene <= 0x711b1) || (scene >= 0x7119c && scene <= 0x7119f)))
			current = 10;
		if (st.changing && current == st.changing)
		{
			while (!st.undo.empty())
			{
				ll_w(st.undo.back().first, st.undo.back().second);
				st.undo.pop_back();
			}
			st.changing = 0;
			Console.WriteLn(Color_StrongGreen, "[TC3 Chapter] Chapter %d loaded (scene %X).", current, scene);
		}
	}

	// Time Crisis 4: select the next of the four regular weapons (the recomp's CampaignInput, weapon part).
	void tc4_next_weapon()
	{
		const u32 st = ll_r(0x5ACD1C);
		if (st < 0x100000 || st > LL_RAM - 0x227C)
			return;
		const u32 slot = ll_r(st + 0x1d4), flags = ll_r(st + 0x18c), mode = (flags >> 20) & 15;
		if (slot >= 4 || ll_r(st + 0x44) == 0 || mode < 1 || mode > 4)
			return;
		for (u32 n = 1; n < 4; ++n)
		{
			const u32 choice = (slot + n) % 4;
			if (choice && !ll_r(st + 0x1b4 + choice * 4))
				continue;
			ll_w(st + 0x18c, (flags & ~0xf00000u) | ((choice + 1) << 20));
			ll_w(st + 0x1ac, (ll_r(st + 0x1ac) & ~0x78u) | (choice << 3));
			ll_w(st + 0x1d4, choice);
			ll_w(st + 0x1d8, 30);
			break;
		}
	}

	int mods_parse_key(const char* e)
	{
		if (!e || !*e)
			return 0;
		if (!e[1])
		{
			const char ch = e[0];
			if (ch >= 'a' && ch <= 'z')
				return ch - 'a' + 'A';
			if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
				return ch;
			return 0;
		}
		const long v = std::strtol(e, nullptr, 0); // a Windows virtual-key number, e.g. 0x20 for Space
		return (v > 0 && v < 256) ? static_cast<int>(v) : 0;
	}
} // namespace

static void TcWide_GameStart();
static void TcWide_Tick();

static void TcGunScan_Start();
void TcMods_GameStart(const char* gameid)
{
	TcGunScan_Start();
	mg = ModGame::None;
	mods_profile = nullptr;
	for (int& h : mods_held)
		h = -1;
	if (!gameid)
		return;
	if (std::strcmp(gameid, "NM00012") == 0)
		mg = ModGame::TC3;
	else if (std::strcmp(gameid, "NM00032") == 0)
		mg = ModGame::TC4;
	else if (std::strcmp(gameid, "NM00021") == 0)
		mg = ModGame::Cobra;
	else if (std::strcmp(gameid, "NM00003") == 0)
		mg = ModGame::VN;
	if (mg == ModGame::None)
		return;
#ifdef _WIN32
	for (const auto& p : lo_profiles)
		if (std::strcmp(gameid, p.id) == 0)
			mods_profile = &p;
#endif
	mods_inf_ammo = mods_env("TC_INF_AMMO");
	mods_inf_lives = mods_env("TC_INF_LIVES") && mg == ModGame::VN;
	mods_vn_extra = mods_env("TC_VN_EXTRA_OUTPUTS") && mg == ModGame::VN;
	mods_pedal_rev = mods_env("TC_PEDAL_REVERSE") && mg == ModGame::TC4;
	mods_next_vk = (mg == ModGame::TC4) ? mods_parse_key(std::getenv("TC_NEXT_WEAPON_KEY")) : 0;
	mods_card_vk = (mg == ModGame::Cobra) ? mods_parse_key(std::getenv("TC_CARD_KEY")) : 0;
	if (const char* cn = std::getenv("TC_CARD_NAME"); cn && *cn)
		mods_card_name = cn;
	else
		mods_card_name = "Player 1";
	if (mods_card_vk)
		Console.WriteLn(Color_StrongGreen, "[TC Mods] Cobra card key is on for card '%s'.", mods_card_name.c_str());
	{
		const char* sh = std::getenv("TC_CARD_SHOOT");
		mods_card_shoot = mg == ModGame::Cobra && !(sh && sh[0] == '0');
	}
	const char* role = std::getenv("TC_LINK_ROLE");
	const char* chap = std::getenv("TC4_CHAPTER");
	// (NF) Also allowed in the two linked copies now: the link launcher gives both the same chapter, so both
	// change their script the same way. Left at 0 (normal start) unless a stage is picked on the menu.
	(void)role;
	mods_chapter = (mg == ModGame::TC4 && chap) ? std::atoi(chap) : 0;
	if (mods_chapter < 1 || mods_chapter > 10)
		mods_chapter = 0;
	{
		const char* c3 = std::getenv("TC3_CHAPTER");
		mods_tc3_chapter = (mg == ModGame::TC3 && c3) ? std::atoi(c3) : 0;
		if (mods_tc3_chapter < 1 || mods_tc3_chapter > 10)
			mods_tc3_chapter = 0;
		tc3_ch = Tc3ChapterState{};
		const char* ff = std::getenv("TC_TC3_FIELD_FIX");
		g_tc3_field_fix.store(mg == ModGame::TC3 && !(role && *role) && ff && std::atoi(ff) == 1, std::memory_order_relaxed);
		if (mods_tc3_chapter || g_tc3_field_fix.load(std::memory_order_relaxed))
			Console.WriteLn(Color_StrongGreen, "[TC Mods] Time Crisis 3 options on: %s%s", mods_tc3_chapter ? "start chapter, " : "",
				g_tc3_field_fix.load(std::memory_order_relaxed) ? "steadier picture" : "");
	}
	{
		const char* t = std::getenv("TC_WIDE_TEST");
		mods_chapter_old = t && (std::atoi(t) & 512);
	}
	{
		const char* cv = std::getenv("TC_VN_CHAPTER");
		mods_vn_chapter = (mg == ModGame::VN && !(role && *role) && cv) ? std::atoi(cv) : 0;
		if (mods_vn_chapter < 1 || mods_vn_chapter > 6)
			mods_vn_chapter = 0;
		vn_ch_armed = true;
		vn_ch_wait = vn_ch_said = 0;
		if (mods_vn_chapter)
		{
			TcEeHookAdd(0x799D70u);
			Console.WriteLn(Color_StrongGreen, "[TC Mods] Vampire Night: each game starts at chapter %d.", mods_vn_chapter);
		}
	}
	TcWide_GameStart();
	if (mods_inf_ammo || mods_inf_lives || mods_vn_extra || mods_pedal_rev || mods_next_vk || mods_chapter)
		Console.WriteLn(Color_StrongGreen, "[TC Mods] Options on: %s%s%s%s%s%s", mods_inf_ammo ? "infinite ammo, " : "", mods_inf_lives ? "infinite lives, " : "",
			mods_vn_extra ? "reload/death outputs, " : "", mods_pedal_rev ? "reverse pedal, " : "", mods_next_vk ? "next weapon key, " : "", mods_chapter ? "chapter select" : "");
}

bool TcMods_PedalReversed()
{
	if (!mods_pedal_rev || !eeMem)
		return false;
	return tc4_code_ok() && ll_playing();
}

// ---- Gun tracker search -------------------------------------------------------------------------
// Works for any of these games and needs no knowledge of the game: it only assumes that somewhere
// the game keeps numbers that follow the gun in a straight-line way. Six still positions are compared;
// what survives is listed with its scale (a) and offset (b): value = b + a * (fraction across/down).
namespace
{
	struct GsCand
	{
		u32 addr;
		u8 type; // 0 float, 1 32-bit whole number, 2 16-bit whole number
		u8 model; // bit 0 follows left-right, bit 1 follows up-down
		float v1, v2;
	};
	bool gs_on = false, gs_done = false;
	std::vector<u8> gs_snap;
	std::vector<GsCand> gs_c;
	float gs_x[6] = {}, gs_y[6] = {};
	u32 gs_n = 0, gs_still = 0;
	std::atomic<float> gs_dx{-1.f}, gs_dy{-1.f};
	float gs_lx = -1.f, gs_ly = -1.f;

	std::chrono::steady_clock::time_point gs_t0;
	bool gs_armed = false;
	// on-screen messages are switched off in this build's settings, so progress is given by sound
	void gs_beep(unsigned hz, unsigned ms)
	{
#ifdef _WIN32
		std::thread([hz, ms]() { Beep(hz, ms); }).detach();
#endif
	}
	u32 gs_lim() { return std::max<u32>(LL_RAM, Ps2MemSize::ExposedRam) - 16u; }
	bool gs_val(const u8* m, u32 a, u8 type, float* out)
	{
		if (type == 0)
		{
			float f;
			std::memcpy(&f, m + a, 4);
			if (!std::isfinite(f) || std::abs(f) > 70000.f)
				return false;
			*out = f;
		}
		else if (type == 1)
		{
			s32 v;
			std::memcpy(&v, m + a, 4);
			if (v > 1100000 || v < -1100000)
				return false;
			*out = static_cast<float>(v);
		}
		else
		{
			s16 v;
			std::memcpy(&v, m + a, 2);
			*out = static_cast<float>(v);
		}
		return true;
	}

	void gs_tick()
	{
		if (!gs_on || gs_done || !eeMem)
			return;
		if (!gs_armed)
		{
			// wait until the game is well into play, so the numbers the game uses in a stage are live
			if (std::chrono::steady_clock::now() - gs_t0 < std::chrono::seconds(75))
				return;
			gs_armed = true;
			gs_still = 0;
			Console.WriteLn(Color_StrongGreen, "[Gun Scan] ready.");
			gs_beep(660, 120);
			return;
		}
		const float dx = gs_dx.load(std::memory_order_relaxed), dy = gs_dy.load(std::memory_order_relaxed);
		const bool same = std::abs(dx - gs_lx) < 0.003f && std::abs(dy - gs_ly) < 0.003f;
		gs_lx = dx;
		gs_ly = dy;
		gs_still = same ? gs_still + 1 : 0;
		if (gs_still != 25 || !(dx > 0.03f && dx < 0.97f && dy > 0.03f && dy < 0.97f))
			return;
		for (u32 i = 0; i < gs_n; i++)
			if (std::abs(dx - gs_x[i]) < 0.08f || std::abs(dy - gs_y[i]) < 0.08f)
				return; // too close to a spot already used (needs a new place both across and down)
		const u32 lim = gs_lim();
		const u8* m = reinterpret_cast<const u8*>(eeMem->Main);
		const u32 k = gs_n;
		gs_x[k] = dx;
		gs_y[k] = dy;
		gs_n++;
		if (k == 0)
		{
			gs_snap.resize(lim + 16u);
			std::memcpy(gs_snap.data(), m, lim + 16u);
		}
		else if (k == 1)
		{
			const u8* o = gs_snap.data();
			gs_c.clear();
			for (u32 a = 0x100000u; a < lim && gs_c.size() < 3000000u; a += 2)
			{
				for (u8 type = (a & 2u) ? 2 : 0; type < 3; type++)
				{
					if (std::memcmp(m + a, o + a, type == 2 ? 2 : 4) == 0)
						continue;
					float v1, v2;
					if (!gs_val(o, a, type, &v1) || !gs_val(m, a, type, &v2))
						continue;
					if (std::abs(v2 - v1) < (type == 0 ? 0.004f : 2.f))
						continue;
					gs_c.push_back(GsCand{a, type, 3, v1, v2});
				}
			}
		}
		else
		{
			std::vector<GsCand> keep;
			keep.reserve(gs_c.size() / 8 + 16);
			for (GsCand c : gs_c)
			{
				float v;
				if (!gs_val(m, c.addr, c.type, &v))
					continue;
				const float sx = (c.v2 - c.v1) / (gs_x[1] - gs_x[0]), sy = (c.v2 - c.v1) / (gs_y[1] - gs_y[0]);
				const float round_off = c.type == 0 ? 0.f : 1.01f;
				if ((c.model & 1) && std::abs(v - (c.v1 + sx * (dx - gs_x[0]))) > 0.025f * std::abs(sx) + round_off)
					c.model &= ~1;
				if ((c.model & 2) && std::abs(v - (c.v1 + sy * (dy - gs_y[0]))) > 0.025f * std::abs(sy) + round_off)
					c.model &= ~2;
				if (c.model)
					keep.push_back(c);
			}
			gs_c.swap(keep);
		}
		Console.WriteLn(Color_StrongGreen, "[Gun Scan] spot %u of 6 at %.4f across, %.4f down; %zu places still match.", k + 1, dx, dy, gs_c.size());
		Host::AddKeyedOSDMessage("tc_gun_scan", fmt::format("Gun search: spot {} of 6 recorded", k + 1), 3.0f);
		gs_beep(gs_n < 6 ? 1000 : 1500, gs_n < 6 ? 90 : 500);
		if (gs_n < 6)
			return;
		gs_done = true;
		u32 shown = 0;
		for (const GsCand& c : gs_c)
		{
			if (shown++ >= 400)
				break;
			float v = 0;
			gs_val(m, c.addr, c.type, &v);
			const bool isx = (c.model & 1) != 0;
			const float s = isx ? (c.v2 - c.v1) / (gs_x[1] - gs_x[0]) : (c.v2 - c.v1) / (gs_y[1] - gs_y[0]);
			const float b = c.v1 - s * (isx ? gs_x[0] : gs_y[0]);
			Console.WriteLn("[Gun Scan] %08X %s follows %s: a=%.4f b=%.4f (now %.4f; left/top edge %.3f, right/bottom edge %.3f)%s", c.addr,
				c.type == 0 ? "float" : c.type == 1 ? "int32" : "int16", isx ? "across" : "down", s, b, v, b, b + s, c.model == 3 ? " [both]" : "");
		}
		Console.WriteLn(Color_StrongGreen, "[Gun Scan] finished: %zu places listed.", gs_c.size());
		Host::AddKeyedOSDMessage("tc_gun_scan", "Gun search finished", 5.0f);
		gs_snap = {};
	}
} // namespace

static void TcGunScan_Start()
{
	const char* v = std::getenv("TC_GUN_SCAN");
	gs_on = v && v[0] == '1';
	gs_done = false;
	gs_armed = false;
	gs_t0 = std::chrono::steady_clock::now();
	gs_n = 0;
	gs_still = 0;
	gs_c.clear();
	if (gs_on)
		Console.WriteLn(Color_StrongGreen, "[Gun Scan] on: hold the gun still for a second at six different spots.");
}

void TcGunScan_Note(float dx, float dy)
{
	gs_dx.store(dx, std::memory_order_relaxed);
	gs_dy.store(dy, std::memory_order_relaxed);
}

static void mods_insert_card()
{
	const ACCardReader::Status st = ACCardReader::GetStatus();
	if (st.card_dir.empty())
		return;
	std::string path = Path::Combine(st.card_dir, mods_card_name + ".card.png");
	if (!FileSystem::FileExists(path.c_str()))
		path = Path::Combine(st.card_dir, mods_card_name + ".bin");
	if (!FileSystem::FileExists(path.c_str()))
	{
		Console.Warning("[TC Mods] No card named '%s' in %s.", mods_card_name.c_str(), st.card_dir.c_str());
		return;
	}
	const std::string paths[1] = {path};
	if (ACCardReader::InsertCard(0, paths))
		Console.WriteLn(Color_StrongGreen, "[TC Mods] Card '%s' put into the reader.", mods_card_name.c_str());
}

void TcCard_Trigger(bool down)
{
	static bool was = false;
	const bool pulled = down && !was;
	was = down;
	if (pulled && mg == ModGame::Cobra)
	{
		g_cbr_shot_x.store(gs_dx.load(std::memory_order_relaxed), std::memory_order_relaxed);
		g_cbr_shot_y.store(gs_dy.load(std::memory_order_relaxed), std::memory_order_relaxed);
		g_cbr_shot_tick.store(g_tc4_tick.load(std::memory_order_relaxed), std::memory_order_relaxed);
	}
	if (!pulled || mg != ModGame::Cobra || !mods_card_shoot || mods_card_name.empty())
		return;
	// only while the game is asking for a card, and only for a shot on the left (YES) half of the picture
	const float x = gs_dx.load(std::memory_order_relaxed), y = gs_dy.load(std::memory_order_relaxed);
	if (!(x > 0.0f && x < 0.5f && y > 0.0f && y < 1.0f) || !ACCardReader::WaitingForCard())
		return;
	mods_insert_card();
}

void TcMods_Tick()
{
	gs_tick();
	if (mg == ModGame::None || !eeMem)
		return;
	// Vampire Night has no fast boot and no opening movie to go by: count it as loaded a moment after
	// its own screen manager exists (the game is drawing its first screens by then).
	if (mg == ModGame::VN)
	{
		static u32 vn_up = 0;
		if (vn_up < 91 && vn_code_ok() && ll_r(0x207790) != 0 && ++vn_up == 90)
		{
			g_tc_vn_up.store(true, std::memory_order_relaxed); // fast boot, if on, ends here
			CabinetLink_SingleLoaded();
		}
		if (mods_vn_chapter)
		{
			if (vn_ch_wait)
				vn_ch_wait--;
			else if (!vn_playing())
				vn_ch_armed = true; // between games: the next game set-up gets the chosen chapter again
		}
	}
	TcWide_Tick();
#ifdef _WIN32
	const LoProfile* p = mods_profile;
	const long long now = LoNow();

	// ---- Vampire Night: Reload and Death output pulses ----
	if (mods_vn_extra && p && p->p2Ammo && lo_profile == p && lo_role == 1)
	{
		static int prev_life[2] = {-1, -1}, prev_ammo[2] = {-1, -1};
		static long long reload_end[2] = {}, death_end[2] = {};
		const u32 life_at[2] = {p->life, p->p2Life}, ammo_at[2] = {p->ammo1, p->p2Ammo};
		for (u32 i = 0; i < 2; i++)
		{
			const std::string pre = i ? "P2_" : "P1_";
			if (reload_end[i] && now >= reload_end[i])
			{
				LoEmit(pre + "Reload", 0);
				reload_end[i] = 0;
			}
			if (death_end[i] && now >= death_end[i])
			{
				LoEmit(pre + "Death", 0);
				death_end[i] = 0;
			}
			const int life = LoRead(life_at[i]), ammo = LoRead(ammo_at[i]);
			if (life < 0 || life > 99 || ammo < 0 || ammo > p->maxAmmo)
			{
				prev_life[i] = prev_ammo[i] = -1;
				continue;
			}
			if (prev_life[i] > 0 && life == 0)
			{
				LoEmit(pre + "Death", 1);
				death_end[i] = now + 100;
			}
			if (life > 0 && prev_ammo[i] >= 0 && ammo > prev_ammo[i] && ammo == p->maxAmmo && !mods_restored[i])
			{
				LoEmit(pre + "Reload", 1);
				reload_end[i] = now + 100;
			}
			mods_restored[i] = false;
			prev_life[i] = life;
			prev_ammo[i] = ammo;
		}
	}

	// ---- infinite ammo / lives ----
	if (mg == ModGame::VN && (mods_inf_ammo || mods_inf_lives) && p && vn_code_ok() && vn_playing())
	{
		const u32 life_at[2] = {p->life, p->p2Life}, ammo_at[2] = {p->ammo1, p->p2Ammo};
		for (u32 i = 0; i < 2; i++)
		{
			if (!vn_active(i))
				continue;
			const u32 lives = ll_r(life_at[i]), ammo = ll_r(ammo_at[i]);
			if (mods_inf_lives && lives > 0 && lives < 3)
				ll_w(life_at[i], 3);
			if (mods_inf_ammo && lives > 0 && lives <= 99 && ammo < 8)
			{
				ll_w(ammo_at[i], 8);
				mods_restored[i] = true;
			}
		}
	}
	else if (mg == ModGame::TC4 && mods_inf_ammo && tc4_code_ok() && ll_playing())
	{
		// the recomp's practice refill: the four regular weapons, never lowering a larger pickup
		const u32 st = ll_r(0x5ACD1C);
		const u32 mode = (ll_r(st + 0x18c) >> 20) & 15;
		if (mode >= 1 && mode <= 4 && ll_r(st + 0x1d4) < 4 && ll_r(st + 0x44) - 1u < 9)
		{
			constexpr u32 stock[] = {9, 150, 30, 3};
			for (u32 i = 0; i < 4; i++)
				if (ll_r(st + 0x1b4 + i * 4) < stock[i])
					ll_w(st + 0x1b4 + i * 4, stock[i]);
		}
	}
	else if (mods_inf_ammo && p && (mg == ModGame::TC3 || mg == ModGame::Cobra))
	{
		// no known refill values here: a count simply is not allowed to drop while the player is in a game
		const int life = p->life ? LoRead(p->life) : 0;
		const bool alive = life >= 1 && life <= 99;
		if (p->weapons > 0)
		{
			const int sel = LoRead(p->ammo2 + p->weapon_sel);
			bool sane = alive && sel >= 0 && sel < p->weapons;
			for (int i = 0; sane && i < p->weapons; i++)
			{
				const int v = LoRead(p->ammo2 + 4 * i);
				sane = v >= 0 && v <= p->maxAmmo;
			}
			for (int i = 0; i < p->weapons && i < 4; i++)
			{
				if (!sane)
				{
					mods_held[i] = -1;
					continue;
				}
				const int v = LoRead(p->ammo2 + 4 * i);
				if (mods_held[i] >= 0 && v < mods_held[i])
					ll_w(p->ammo2 + 4 * i, static_cast<u32>(mods_held[i]));
				else
					mods_held[i] = v;
			}
		}
		else
		{
			const int a = LoRead(p->ammo1), b = LoRead(p->ammo2);
			if (!alive || a != b || a < 0 || a > p->maxAmmo)
				mods_held[0] = -1;
			else if (mods_held[0] >= 0 && a < mods_held[0])
			{
				ll_w(p->ammo1, static_cast<u32>(mods_held[0]));
				ll_w(p->ammo2, static_cast<u32>(mods_held[0]));
			}
			else
				mods_held[0] = a;
		}
	}

	// ---- Cobra: key that inserts this cabinet's Psycho-Gun card ----
	if (mods_card_vk)
	{
		static bool card_was = false;
		const bool down = (GetAsyncKeyState(mods_card_vk) & 0x8000) != 0;
		if (down && !card_was)
		{
			mods_insert_card();
		}
		card_was = down;
	}

	// ---- Time Crisis 4 true 16:9: compare key (TC_WIDE_TEST 128). K switches between the PC port's full
	// handling (two beeps) and the simpler keep-shape rule (one beep) so the two can be seen back to back.
	{
		static int compare = -1;
		if (compare < 0)
		{
			const char* t = std::getenv("TC_WIDE_TEST");
			compare = (t && (std::atoi(t) & 128)) ? 1 : 0;
		}
		static bool was = false;
		const bool down = compare && (GetAsyncKeyState('K') & 0x8000) != 0;
		if (down && !was && g_tc4_wide_hud.load(std::memory_order_relaxed))
		{
			const int m = g_tc4_hud_mode.load(std::memory_order_relaxed) ? 0 : 1;
			g_tc4_hud_mode.store(m, std::memory_order_relaxed);
			Console.WriteLn(Color_StrongGreen, "[TC Wide] Compare key: now using the %s.", m ? "simpler keep-shape rule" : "PC port's full handling");
			Beep(m ? 700 : 1100, 60);
			if (!m)
				Beep(1100, 60);
		}
		was = down;
	}

	// ---- Time Crisis 4: next weapon key ----
	if (mods_next_vk)
	{
		static bool was = false;
		const bool down = (GetAsyncKeyState(mods_next_vk) & 0x8000) != 0;
		if (down && !was && tc4_code_ok() && ll_playing())
			tc4_next_weapon();
		was = down;
	}
#endif

	// ---- Time Crisis 4: start from a chosen chapter (one copy only) ----
	if (mods_tc3_chapter && mg == ModGame::TC3)
	{
		static u32 tc3_frame = 0;
		tc3_chapter_tick(++tc3_frame);
	}
	if (mods_chapter && tc4_code_ok() && !mods_chapter_old)
	{
		// once a second until it takes (and again if the game ever reloads its data)
		static u32 wait = 0;
		if ((wait++ % 60) == 0 && tc4_start_patch(mods_chapter))
			Console.WriteLn(Color_StrongGreen, "[TC4 Chapter] The game will start straight on chapter %d.", mods_chapter);
	}
	else if (mods_chapter && tc4_code_ok())
	{
		static u32 frame = 0, hidden = 0;
		static bool sent = false;
		const int r = tc4_chapter(++frame, 0);
		if (r == -2)
			sent = false;
		else if (r == -1 && !sent)
		{
			sent = true;
			tc4_chapter(frame, mods_chapter);
		}
		// The game has to reach the prologue's first play point before it can be sent to another chapter.
		// Run that stretch (tutorial, prologue opening, the chapter's own loading) fast, unseen and silent,
		// so the player goes from the mode choice straight to the chosen chapter. Never longer than
		// three game minutes, in case the game does not get there.
		const bool want = (r == -2 && !sent) || (sent && tc4_cs.changing != 0);
		hidden = want ? hidden + 1 : 0;
		const bool on = want && hidden < 60 * 180;
		if (on != g_tc4_chapter_skip.load(std::memory_order_relaxed))
		{
			g_tc4_chapter_skip.store(on, std::memory_order_relaxed);
			Console.WriteLn(Color_StrongGreen, "[TC4 Chapter] %s", on ? "Running through the prologue unseen." : (want ? "Gave up hiding the prologue (took too long)." : "Picture and sound back on."));
		}
	}
	else if (g_tc4_chapter_skip.load(std::memory_order_relaxed))
		g_tc4_chapter_skip.store(false, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------
// TC mods (NF): optional true 16:9 view (TC_WIDE=1, one copy only, off by default). First pass.
//
// The 3D camera is widened inside the game, the aim is corrected to match, and the picture is shown
// as 16:9 while that camera is in use. 2D parts (HUD, menus) are not redrawn: where the picture is
// 16:9 they are simply stretched. Methods and game addresses from the recomps by davidptrssvea
// (GPL-3.0): Time Crisis 4 Recomp (system256/arcade-safe-r13/tc4_camera.inl), Vampire Night Recomp
// (patches/ps2recomp.patch) and Cobra The Arcade Recomp (cobra/cbr_wide.hpp).
// ---------------------------------------------------------------------------------------------
namespace
{
	bool wide_req = false, wide_active = false;
	bool wide_hud_fix = true; // TC_WIDE_HUD_FIX=0 leaves Time Crisis 4's flat pictures stretched
	u64 wide_tick = 0, wide_cam_frame = 0;
	constexpr float wide_k = 0.75f; // 4:3 over 16:9

	// what the wide-view hooks saw, printed now and then while the view is requested but not on
	struct WideDiag
	{
		u32 calls = 0, badsrc = 0, badgp = 0, arm = 0, apply = 0, fail = 0, shown = 0;
	} wdiag;

	float wf(u32 a)
	{
		float x;
		std::memcpy(&x, eeMem->Main + a, 4);
		return x;
	}
	void wwf(u32 a, float x) { std::memcpy(eeMem->Main + a, &x, 4); }
	bool wnear(float a, float b) { return std::isfinite(a) && std::abs(a - b) < 0.001f * (1.f + std::abs(b)); }
	// the arcade boards expose more memory than a home console (the stack sits near 128 MB)
	u32 wlim() { return std::max<u32>(LL_RAM, Ps2MemSize::ExposedRam); }
	bool wram(u32 a, u32 need) { return a >= 0x100000u && a <= wlim() - need && !(a & 3u); }
	void wide_set(bool on, const char* game)
	{
		if (wide_active == on)
			return;
		wide_active = on;
		g_tc4_wide_hud.store(on && mg == ModGame::TC4 && wide_hud_fix, std::memory_order_relaxed);
		g_tc3_wide.store(on && mg == ModGame::TC3 && wide_hud_fix, std::memory_order_relaxed);
		g_cbr_probe.store(on && mg == ModGame::Cobra, std::memory_order_relaxed);
		g_tc4_epoch.fetch_add(1, std::memory_order_relaxed);
		static int said = 0;
		if (said++ < 40)
			Console.WriteLn(Color_StrongGreen, "[TC Wide] %s view %s (frame %llu).", game, on ? "16:9" : "4:3", static_cast<unsigned long long>(wide_tick));
	}

	// ---------------- Time Crisis 4 ----------------
	constexpr bool tc4_game_view(u32 stage, u32 area, u32 phase) { return (stage && phase == 1) || (stage == 3 && area == 3 && phase == 2); }

	void tc4_wide_hook(u32 pc)
	{
		if (!tc4_code_ok())
			return;
		const u32 src = cpuRegs.GPR.n.ra.UL[0] - 8;
		if (pc == 0x26e3d0)
		{
			// the game uses f21 (half width) for the shot and the pointer: narrow it once per player update
			if (src == 0x27c09c && wide_active)
				fpuRegs.fpr[21].f *= wide_k;
			return;
		}
		if (pc == 0x1a80b0)
			wdiag.calls++;
		if (pc != 0x1a80b0 || src != 0x197a3c)
		{
			wdiag.badsrc++;
			return;
		}
		constexpr u32 proj = 0xa2d380, clip = 0xa2d680, screen = 0xa2d980;
		constexpr u32 viewport = 0xa2dc80, lens = 0xa2e280, view = 0xa2e580, visibility = 0xa2d080;
		const u32 state = ll_r(0x5acd1c);
		const bool game = state >= 0x100000u && state <= LL_RAM - 0x227cu &&
			tc4_game_view(ll_r(state + 0x2260), ll_r(state + 0x2264), ll_r(state + 0x2268));
		const bool valid = wf(proj + 44) == 1.f && wf(viewport + 44) == -1.f && wf(proj + 20) < -0.01f && wf(proj + 20) > -5.f;
		const bool wide = game && valid;
		wdiag.apply++;
		wdiag.fail = (game ? 0u : 1u) | (valid ? 0u : 2u);
		if (wide || (valid && wide_active))
		{
			const float h = wf(proj + 20) * (wide ? wide_k : 1.0f);
			const float focal = -2000.f * h;
			if (wf(visibility + 44) == 1.f && ll_r(0xa31eb0) == 0x00e00280u)
				wwf(visibility, h * (2000.f / 640.f));
			wwf(proj, h);
			wwf(viewport, focal);
			wwf(lens, focal);
			for (u32 i = 0; i < 64; i += 16)
			{
				wwf(clip + i, wf(view + i) * h);
				wwf(screen + i, wf(view + i) * focal + wf(screen + i + 12) * 2048.f);
			}
		}
		wide_cam_frame = wide_tick;
		g_tc4_cam_frame.store(wide_tick, std::memory_order_relaxed);
		wide_set(wide, "Time Crisis 4");
	}

	// ---------------- Time Crisis 3 (TST3 card) ----------------
	// After the Time Crisis 3 PC port by davidptrssvea (GPL-3.0; dev/camera.inl and dev/input.inl). Its
	// addresses are for the TST2 card; this card's code sits 0xa0 lower and its data 0xc00 lower.
	constexpr u32 tc3_jal(u32 target) { return 0x0c000000u | (target >> 2); }
	constexpr u32 TC3_D = 0xc00;
	u32 tc3_n[4] = {}; // check-up: camera, shot ray, impact, other
	u32 tc3_ray[2] = {}, tc3_ray_a1 = 0, tc3_ray_z = 0; // check-up: ray calls from the shot code, readable
	float tc3_ray_x = 0.f;
	u32 tc3_ray_other = 0, tc3_ray_other_src = 0; // the same routine called from elsewhere
	bool tc3_code_ok()
	{
		return ll_r(0x201608) == tc3_jal(0x20dfa0) && ll_r(0x206270) == tc3_jal(0x202900) &&
			ll_r(0x15c3f8) == tc3_jal(0x20a590) && ll_r(0x17b2a0) == tc3_jal(0x209e40);
	}
	// the wide camera is used while a level is on screen and taking shots, not in titles, movies or results
	bool tc3_game_view()
	{
		const u32 flags = ll_r(0x1df5674 - TC3_D), ptr = ll_r(0x187d960 - TC3_D);
		const u32 scene = (ptr >= 0x100000u && ptr <= 0x1fffffcu) ? ll_r(ptr) : 0u;
		const bool level = (scene >= 0x710a7 && scene <= 0x711b5) || (scene >= 0x71ca9 && scene <= 0x71cac) ||
			scene == 0x720cc || scene == 0x720cd || scene == 0x70b2f || scene == 0x70b30;
		return !(flags & 0x4000) && ((flags & 0x100) || (level && (flags & 4)));
	}
	void tc3_wide_hook(u32 pc)
	{
		if (!wide_active)
			return;
		const u32 src = cpuRegs.GPR.n.ra.UL[0] - 8;
		if (pc == 0x20dfa0 || pc == 0x202900)
		{
			// Only the main view. The sideways lens is rebuilt from the vertical one each time, so the
			// game's repeated culling and viewport passes never build up a scale.
			const u32 arg = cpuRegs.GPR.n.a0.UL[0] & 0x1FFFFFFFu;
			bool hit = false;
			const bool last = pc == 0x202900;
			if (last)
				hit = src == 0x206270 && cpuRegs.GPR.n.a0.UL[0] == 0;
			else if (src == 0x201608 || src == 0x202a20)
				hit = arg == 0x1dd0f80 - TC3_D;
			else if (src == 0x2027b8)
				hit = arg == 0x1dd0680 - TC3_D;
			if (!hit)
				return;
			const float f = -wf(0x1dd1594 - TC3_D);
			if (f > 10.f && f < 5000.f)
			{
				tc3_n[0]++;
				wwf(0x1dd1580 - TC3_D, f * wide_k);
				wwf(0x1dd0f80 - TC3_D, f * wide_k);
				wwf(0x1dd0680 - TC3_D, wf(0x1dd0694 - TC3_D) * wide_k);
				if (last)
					wwf(0x1dd0380 - TC3_D, -f * wide_k / 640.f);
			}
		}
		else if (pc == 0x20a590)
		{
			// the game turns the gun position into a ray into the scene: widen it to match the camera
			if (src != 0x15c3f8 && src != 0x15c528 && src != 0x15c588 && src != 0x15c614 && src != 0x15c830 &&
				src != 0x15c888 && src != 0x10d904)
			{
				tc3_ray_other++;
				tc3_ray_other_src = src;
				return;
			}
			// The ray is a temporary of the caller's and may sit outside the plain main memory range
			// (first try: no ray was ever changed), so read it the way the game itself would.
			const u32 p = cpuRegs.GPR.n.a1.UL[0];
			tc3_ray[0]++;
			tc3_ray_a1 = p;
			if (p < 0x100000u || (p & 3u))
				return;
			const u32 xb = memRead32(p), z = memRead32(p + 8);
			float x;
			std::memcpy(&x, &xb, 4);
			tc3_ray_z = z;
			tc3_ray_x = x;
			tc3_ray[1]++;
			if (z == 0xc01a827au && x >= -1.5f && x <= 1.5f)
			{
				tc3_n[1]++;
				const float wide = x / wide_k;
				u32 wb;
				std::memcpy(&wb, &wide, 4);
				memWrite32(p, wb);
			}
		}
		else if (pc == 0x209e40 && src == 0x17b2a0)
		{
			// where a shot's impact effect is placed uses its own screen-to-scene step
			tc3_n[2]++;
			fpuRegs.fpr[21].f /= wide_k;
		}
	}

	// ---------------- Vampire Night ----------------
	u32 vn_wd[8] = {}; // how often each wide-view step ran (check-up log)
	float vn_wd_x = 0.f; // last shot's sideways aim value as the game had it
	u32 vn_gp = 0;
	float vn_whole_w = 600.f, vn_whole_last[4] = {}, vn_sizes[40] = {};
	u32 vn_whole_n = 0, vn_whole_said = 0, vn_size_said = 0;
	u32 vn_cull_n = 0; // check-up: how often the scenery culling step ran
	bool vn_hud_edges = true; // TC_WIDE_TEST 1024 keeps every HUD piece in the middle instead
	u32 vn_place_n[3] = {}; // check-up: pieces put left, middle, right
	u32 vn_edge_said = 0;
	u64 vn_run_tick = 0; // the piece drawn just before this one: same frame, its height on screen, right end, where it went
	float vn_run_y = 0.f, vn_run_hi = 0.f, vn_run_place = 1.f;
	// trial values (settings file, [SinglePlayer] Wide_Cam / Wide_Aim / Wide_HUD); defaults = the recomp's
	float vn_cam_k = 1.0f / wide_k, vn_aim_k = 1.0f / wide_k, vn_hud_k = (1.0f - wide_k) * 0.5f;
	float wide_envf(const char* name, float def, float lo, float hi)
	{
		const char* v = std::getenv(name);
		if (!v || !*v)
			return def;
		const float f = static_cast<float>(std::atof(v));
		return (std::isfinite(f) && f >= lo && f <= hi) ? f : def;
	}
	void vn_wide_hook(u32 pc)
	{
		if (!vn_code_ok())
			return;
		constexpr float s = 1.0f / wide_k;
		const u32 src = cpuRegs.GPR.n.ra.UL[0] - 8;
		float& f12 = fpuRegs.fpr[12].f;
		switch (pc)
		{
			case 0x1775C0: // 3D projection, and 2D kept in proportion
				vn_wd[0]++;
				f12 *= vn_cam_k;
				break;
			case 0x178940:
				vn_wd[1]++;
				f12 *= s;
				break;
			case 0x197CB0: // shot ray and sight
				vn_wd[2]++;
				vn_wd_x = f12;
				f12 *= vn_aim_k;
				break;
			case 0x17B230:
				if (src == 0x1B03E4)
					vn_wd[3]++;
				else if (src == 0x1B0B00)
					vn_wd[4]++;
				if (src == 0x1B03E4 || src == 0x1B0B00)
					f12 *= vn_aim_k;
				else if (vn_hud_edges && (src == 0x1B1384 || (src >= 0x1B17C0 && src < 0x1B1F10)))
				{
					// dispBulletLoop and dispLife: the ammo column and the life markers are small models placed
					// just in front of the camera (0.02 away), left of centre for player 1 and right for
					// player 2. Slide each one outwards by a third of the 4:3 half-width at that distance, so
					// the groups sit as close to the wide screen's edges as they did to the 4:3 ones. Pieces
					// placed at the middle (or relative to another piece) are left alone.
					const float x = f12, z = fpuRegs.fpr[14].f;
					if (std::isfinite(x) && std::isfinite(z) && std::abs(x) >= 0.004f && std::abs(x) < 0.03f && z < -0.005f && z > -0.1f)
					{
						vn_place_n[x < 0.f ? 0 : 2]++;
						const float half = -z * (320.f / 388.008f); // the HUD's own lens
						f12 = x + (x < 0.f ? -1.f : 1.f) * half * (s - 1.f);
					}
				}
				break;
			case 0x193350: // muzzle flash and tracer
				if (src == 0x1B0890)
				{
					vn_wd[5]++;
					f12 *= vn_aim_k;
				}
				break;
			case 0x17A640:
				if (src == 0x1B0950)
				{
					vn_wd[6]++;
					const u32 point = cpuRegs.GPR.n.a0.UL[0] & 0x1FFFFFFFu;
					if (point <= wlim() - 4)
						wwf(point, wf(point) * vn_aim_k);
				}
				break;
			case 0x178DD8:
				// 2D sprites (HUD, text, logos): the game places them from the left edge, so once they are
				// narrowed to keep their shape they sat to the left. Move them to the middle: the 4:3 layout
				// stays together in the centre of the wide picture. Runs once per sprite, before its corners.
				if (cpuRegs.GPR.n.v1.UL[0] == 0 && ll_r(0x178dd8) == 0x28620004u)
				{
					vn_wd[7]++;
					vn_gp = cpuRegs.GPR.n.gp.UL[0];
					const u32 wa = (cpuRegs.GPR.n.gp.UL[0] - 0x7d10u) & 0x1FFFFFFFu;
					if (wa <= LL_RAM - 4)
					{
						const float width = wf(wa);
						// The sprite's four corners as the game has them, before they are scaled and placed.
						// Pictures that span the whole screen (fades, the game's own copy of the picture for
						// glow and blur, film bars) are not HUD pieces: moved to the middle they left a strip
						// uncovered and showed up as black blocks at the edges. Leave those where they are.
						const u32 sp = cpuRegs.GPR.n.sp.UL[0];
						float lo = 1e9f, hi = -1e9f, ylo = 1e9f, yhi = -1e9f;
						for (u32 i = 0; i < 4; i++)
						{
							const u32 xb = memRead32(sp + 0xe0 + i * 8), yb = memRead32(sp + 0xe4 + i * 8);
							float x, y;
							std::memcpy(&x, &xb, 4);
							std::memcpy(&y, &yb, 4);
							lo = std::min(lo, x), hi = std::max(hi, x);
							ylo = std::min(ylo, y), yhi = std::max(yhi, y);
						}
						const bool whole = std::isfinite(lo) && std::isfinite(hi) && (hi - lo) >= vn_whole_w;
						if (whole)
						{
							vn_whole_n++;
							if (vn_whole_said < 24 && (hi - lo != vn_whole_last[1] - vn_whole_last[0] || yhi - ylo != vn_whole_last[3] - vn_whole_last[2]))
							{
								vn_whole_said++;
								Console.WriteLn("[TC Wide] Vampire Night whole-screen picture left in place: x %.1f..%.1f y %.1f..%.1f (screen %.1f).", lo, hi, ylo, yhi, width);
							}
							vn_whole_last[0] = lo, vn_whole_last[1] = hi, vn_whole_last[2] = ylo, vn_whole_last[3] = yhi;
						}
						else if (std::isfinite(width) && width > 0.f && width < 8192.f)
						{
							// Small pieces that sit wholly in the left or right part of the 4:3 layout are the
							// players' own gauges (ammo, life, reload and join prompts): put those against the
							// screen edges. Everything else stays together in the middle. (Layout is 640 wide.)
							float place = 1.f; // 0 = left edge, 1 = middle, 2 = right edge
							// Only while a game is being played: text is drawn a letter at a time, and on the title
							// and warning screens an edge rule pulled words apart to the two sides.
							// ...and only while the game is showing its own gauges (its screen task in mode 2 or 4, the
							// same test its life display uses): in story scenes the captions, which are also drawn in
							// pieces from the left, were being taken for a left-hand player's label and moved over.
							if (vn_hud_edges && vn_playing() && vn_hud_shown() && std::isfinite(lo) && std::isfinite(hi) && hi - lo < 300.f)
							{
								// a piece that carries straight on from the one before (the next letter of a word,
								// the next tile of a picture) goes wherever that one went, so words stay whole
								const bool run = vn_run_tick == wide_tick && std::abs(ylo - vn_run_y) < 3.f && lo >= vn_run_hi - 6.f && lo <= vn_run_hi + 48.f;
								if (run)
									place = vn_run_place;
								else if (ylo >= 300.f)
								{
									// lower third: the players' own gauges ("1p", the other player's join prompt)
									// go against the screen edges, with the ammo and life models
									if (hi <= 215.f)
										place = 0.f;
									else if (lo >= 425.f)
										place = 2.f;
								}
								else
								{
									// higher up: pop-ups that belong to one player (RELOAD and the like) keep their place
									// beside that player's gauges. Anything starting nearer the centre is centred text
									// and stays in the middle.
									// (The user checked 4:3: RELOAD starts right above the top of that player's ammo
									// column, so these move out by the same amount as the ammo and life, not half.)
									// (A piece that starts on the left but reaches past the middle is the first tile of
									// something centred, such as a long bar across the top: that stays in the middle, and
									// the tiles that follow it stay with it.)
									if (lo < 160.f && hi <= 310.f)
										place = 0.f;
									else if (lo >= 330.f)
										place = 2.f;
								}
								vn_run_tick = wide_tick;
								vn_run_y = ylo;
								vn_run_hi = hi;
								vn_run_place = place;
							}
							if (place != 1.f && vn_edge_said < 40)
							{
								vn_edge_said++;
								Console.WriteLn("[TC Wide] Vampire Night piece placed %.1f (0 left edge, 1 middle, 2 right edge): x %.1f..%.1f y %.1f..%.1f.", place, lo, hi, ylo, yhi);
							}
							vn_place_n[place < 0.75f ? 0 : place > 1.25f ? 2 : 1]++;
							fpuRegs.fpr[4].f += width * vn_hud_k * place;
						}
						if (vn_size_said < 40 && std::isfinite(lo) && std::isfinite(hi))
						{
							// check-up: the widest pictures seen, once each
							const float w = hi - lo;
							bool known = false;
							for (u32 i = 0; i < vn_size_said; i++)
								known |= std::abs(vn_sizes[i] - w) < 2.f;
							if (!known && w >= 300.f)
							{
								vn_sizes[vn_size_said++] = w;
								Console.WriteLn("[TC Wide] Vampire Night picture size: x %.1f..%.1f y %.1f..%.1f.", lo, hi, ylo, yhi);
							}
						}
					}
				}
				break;
			case 0x1B5404:
				// CheckCulling: the game drops scenery pieces that lie outside its 4:3 view, so in the wide
				// view pieces at the sides went missing and left black holes at the screen edges. Its limit is
				// (depth - radius/sin) times a fixed 4:3 factor; stretch the depth term so the limit comes out
				// a third wider. f4 = depth, f5 = the piece's radius, and f4 is only used for that sum.
				if (ll_r(0x1b5404) == 0xC7828D50u && ll_r(0x1b5430) == 0x46002001u)
				{
					const float sn = wf(0x2076c8); // VIEW_ANG_W2_SIN
					if (std::isfinite(sn) && sn > 0.01f && sn <= 1.f)
					{
						vn_cull_n++;
						const float reach = fpuRegs.fpr[5].f / sn;
						fpuRegs.fpr[4].f = (fpuRegs.fpr[4].f - reach) * s + reach;
					}
				}
				break;
			case 0x17B0F4: // film bars and fades
				if ((src >= 0x1ADDD0 && src < 0x1AE410) || src == 0x1AE470)
					f12 *= s;
				break;
			default:
				break;
		}
	}

	// ---------------- Cobra The Arcade ----------------
	struct CbrWide
	{
		u64 fresh = 0, applied = 0;
		bool armed = false, changed = false;
	} cbr;
	bool cbr_scale_k = false;
	u32 cbr_dbg_sp = 0, cbr_dbg_arg = 0;
	u32 cbr_ray[6] = {}, cbr_ray_sp = 0, cbr_ray_a1 = 0; // shot-ray step: how far each call got (check-up log)
	float cbr_ray_v[3] = {};
	// check-up: what one shot-ray call was given and what it returned (first 40 only)
	struct CbrRayLog { u32 site = 0, out = 0, mat = 0; float before = 0, after = 0, y = 0; bool open = false; } cbr_rl;
	u32 cbr_rl_n = 0;
	// check-up: after a shot near the side of the picture, look through memory for positions that lie
	// along the shot as the game was given it (E) and along the shot as it would be on a 4:3 picture (U)
	float cbr_sc_c[3] = {}, cbr_sc_e[3] = {}, cbr_sc_u[3] = {};
	u32 cbr_sc_frames = 0, cbr_sc_shots = 0, cbr_sc_frame_no = 0;
	float cbr_sc_gx = 0, cbr_sc_gy = 0;
	bool cbr_sc_on = false; // TC_WIDE_TEST=16 turns the after-shot memory search on
	std::vector<u8> cbr_snap; // memory as it was at the moment of the shot
	void cbr_scan()
	{
		if (!cbr_sc_frames || !eeMem)
			return;
		cbr_sc_frames--;
		cbr_sc_frame_no++;
		// third search: only numbers that changed since the shot. Looks for (V) a position seen from
		// the camera that lies along the 4:3 line of the shot, and (F) any flat sideways position at
		// three quarters of the gun's distance from the middle.
		const u32 end = wlim() - 16u;
		if (cbr_snap.size() < end + 16u)
			return;
		const float gx = cbr_sc_gx, ry = cbr_sc_gy; // ry is already the shot's up-down value
		const float tx = std::abs(gx) / 2.41421356f, ty = std::abs(ry) / 2.41421356f;
		const float xbase[3] = {0.f, 320.f, 2048.f};
		u32 shown = 0, nv = 0, nf = 0;
		const u8* m = reinterpret_cast<const u8*>(eeMem->Main);
		const u8* o = cbr_snap.data();
		for (u32 a = 0x100000u; a < end; a += 4)
		{
			if (std::memcmp(m + a, o + a, 4) == 0)
				continue;
			float p[3];
			s32 q;
			std::memcpy(p, m + a, 12);
			std::memcpy(&q, m + a, 4);
			const char* kind = nullptr;
			const float az = std::abs(p[2]);
			if (az > 0.5f && az < 500.f && std::abs(std::abs(p[0]) / az - tx) < 0.004f * tx + 0.0005f && std::abs(std::abs(p[1]) / az - ty) < 0.01f * ty + 0.002f)
			{
				kind = "V";
				nv++;
			}
			else
			{
				for (u32 i = 0; i < 3 && !kind; i++)
				{
					const float want = xbase[i] + 240.f * gx;
					if (std::abs(p[0] - want) < 0.5f)
						kind = "Ff";
					else if (std::abs(static_cast<float>(q) * (1.f / 16.f) - want) < 0.5f)
						kind = "Fi";
				}
				if (kind)
					nf++;
			}
			if (!kind || shown >= 50)
				continue;
			shown++;
			const u32 base = a & ~15u;
			Console.WriteLn("[TC Wide] Cobra changed shot=%u frame=%u %s at %08X: %.4f,%.4f,%.4f (%08X %08X %08X) before: %08X %08X %08X %08X %08X %08X %08X %08X",
				cbr_sc_shots, cbr_sc_frame_no, kind, a, p[0], p[1], p[2], ll_r(a), ll_r(a + 4), ll_r(a + 8),
				ll_r(base - 32), ll_r(base - 28), ll_r(base - 24), ll_r(base - 20), ll_r(base - 16), ll_r(base - 12), ll_r(base - 8), ll_r(base - 4));
		}
		Console.WriteLn("[TC Wide] Cobra changed shot=%u frame=%u gun=%.4f shot-y=%.4f from-camera=%u flat=%u", cbr_sc_shots, cbr_sc_frame_no, gx, ry, nv, nf);
	}
	constexpr u32 cbr_slot = 0x59B138, cbr_desc = 0xBCB500, cbr_focal = 0xBCB470;
	constexpr u32 cbr_vis = 0xBC6780, cbr_proj = 0xBC6A80, cbr_viewport = 0xBC7380, cbr_lens = 0xBC7980;

	// the recomp sees the score and clock in its renderer; here "in a game" is the player's life value
	bool cbr_gameplay()
	{
		const u32 life = ll_r(0x59bb60);
		return life >= 1 && life <= 99;
	}

	u32 cbr_eng_n = 0, cbr_eng_obj = 0;
	float cbr_eng_v[5] = {};
	u32 cbr_fx_n[4] = {}, cbr_test = 0;
	float cbr_fx_w[2] = {};
	u32 cbr_ring_n[7] = {}, cbr_ring_skip = 0; // check-up: narrowed pieces per path; trial: paths left alone
	float cbr_ring_last[7][4] = {};
	void cbr_ring(u32 src, u32 target, u32 sp, u32 arg, u32 arg1, u32 reg16, u32 reg17, u32 slot)
	{
		unsigned path;
		switch (src)
		{
			case 0x26B0C8: path = 0; break; // whole, centred cursor quad
			case 0x26B120: path = 1; break; // four rotated quadrants
			case 0x25F438: path = 2; break; // target rim and segments
			case 0x25FD90: path = 3; break; // two strips, settled
			case 0x25FDE8: path = 4; break;
			case 0x25FF44: path = 5; break; // two strips, expanding
			case 0x25FF9C: path = 6; break;
			default: return;
		}
		if (target != (path < 2 ? 0x274230u : 0x25F4B0u))
			return;
		if (!(cbr.changed && wide_active) || slot != 0)
			return;
		if ((sp & 15u) || !wram(sp, 0x180))
			return;
		if (path < 2)
		{
			if (arg != sp + 0xB0u || !wram(arg, 0xC0))
				return;
			const u32 mode = ll_r(arg + 0xB0), corners = ll_r(arg + 0xB8);
			if (mode != (path == 0 ? 1u : 0u) || corners != 0x5827B0u + mode * 64u)
				return;
			const float cx = wf(arg + 48), cy = wf(arg + 52), w = wf(arg + 96), h = wf(arg + 100);
			if (w == 0.f && h == 0.f)
				return;
			const float u = wf(arg), v = wf(arg + 16);
			if (!wnear(cx, 1728.f + wf(arg + 80)) || !wnear(cy, 1936.f + wf(arg + 84)) || !(w > 0 && w <= 2048 && h == w) || wf(arg + 32) != 0)
				return;
			const float extent = std::sqrt(u * u + v * v);
			if (!std::isfinite(extent) || std::abs(extent - w) > .02f * w)
				return;
			cbr_ring_n[path]++;
			cbr_ring_last[path][0] = cx; cbr_ring_last[path][1] = cy; cbr_ring_last[path][2] = u; cbr_ring_last[path][3] = v;
			if (cbr_ring_skip & 1u)
				return;
			wwf(arg, u * wide_k);
			wwf(arg + 16, v * wide_k);
			return;
		}
		if (arg != arg1 || (arg & 15u))
			return;
		const u32 region = arg & 0xE0000000u;
		if (region && region != 0x20000000u && region != 0x80000000u && region != 0xA0000000u)
			return;
		const u32 point = (arg >= 0x30000000u && arg - 0x30000000u < wlim()) ? arg - 0x30000000u : arg - region;
		if (!wram(point, 16))
			return;
		const bool rim = path == 2;
		if (rim)
		{
			if (reg16 != sp + 0x168u || arg != reg17 + 16u)
				return;
		}
		else if (reg17 > 1 || arg != reg16 + ((path == 3 || path == 5) ? 16u : 48u))
			return;
		const u32 center = rim ? reg16 : sp + 0xF0u;
		if (!wram(center, 8))
			return;
		const float cx = wf(center), cy = wf(center + 4);
		const float x = wf(point), y = wf(point + 4), z = wf(point + 8), w = wf(point + 12);
		if (z != 16777215.f || w != (rim ? 1.f : 2.f))
			return;
		if (!(cx >= 100.f && cx <= 4000.f && std::abs(cy) < 8192.f && std::abs(x - cx) <= 512.f && std::abs(y - cy) <= 256.f))
			return;
		cbr_ring_n[path]++;
		cbr_ring_last[path][0] = cx; cbr_ring_last[path][1] = cy; cbr_ring_last[path][2] = x; cbr_ring_last[path][3] = y;
		if (cbr_ring_skip & 2u)
			return;
		wwf(point, cx + wide_k * (x - cx));
	}

	void cbr_wide_hook(u32 target)
	{
		wdiag.calls++;
		if (cpuRegs.GPR.n.gp.UL[0] != 0x5A1EF0u)
		{
			wdiag.badgp++;
			return;
		}
		const u32 src = cpuRegs.GPR.n.ra.UL[0] - 8;
		// the game's pointers can carry a segment in their top bits; work with the plain memory address
		const auto plain = [](u32 x) { return (x >= 0x80000000u && x < 0xC0000000u) ? (x & 0x1FFFFFFFu) : (x >= 0x20000000u && x < 0x30000000u) ? x - 0x20000000u : x; };
		const u32 sp = plain(cpuRegs.GPR.n.sp.UL[0]), arg = plain(cpuRegs.GPR.n.a0.UL[0]), arg1 = plain(cpuRegs.GPR.n.a1.UL[0]);
		const u32 reg16 = plain(cpuRegs.GPR.n.s0.UL[0]), reg17 = plain(cpuRegs.GPR.n.s1.UL[0]), reg20 = plain(cpuRegs.GPR.n.s4.UL[0]);
		const u32 slot = ll_r(cbr_slot);
		// Two of the game's effect drawers build their own lens table from the 4:3 lens value instead of
		// using the camera's tables, so their pictures (the orange shot burst among them) landed in the
		// wrong place sideways on a wide picture. Give them the wide width so they agree with the camera.
		// check-up and trial: the effect engine keeps one lens value of its own (TC_WIDE_TEST 32 = narrow it, 64 = widen it)
		if (target == 0x1C4B90u)
		{
			cbr_eng_n++;
			cbr_eng_obj = arg;
			for (u32 i = 0; i < 5; i++)
				cbr_eng_v[i] = fpuRegs.fpr[12 + i].f;
			if (cbr.changed && wide_active && src == 0x1C18E8u)
			{
				if (cbr_test & 32u)
					fpuRegs.fpr[12].f *= wide_k;
				else if (cbr_test & 64u)
					fpuRegs.fpr[12].f /= wide_k;
			}
			return;
		}
		if (target == 0x247340u)
		{
			const bool fx_a = src == 0x1F9114u, fx_b = src == 0x2DEC90u;
			if (!fx_a && !fx_b)
				return;
			cbr_fx_n[fx_a ? 0 : 1]++;
			cbr_fx_w[fx_a ? 0 : 1] = fpuRegs.fpr[15].f;
			if (!(cbr.changed && wide_active) || slot != 0 || (cbr_test & (fx_a ? 4u : 8u)))
				return;
			cbr_fx_n[fx_a ? 2 : 3]++;
			fpuRegs.fpr[15].f /= wide_k;
			return;
		}
		const u64 t = wide_tick;
		if (target == 0x274230u || target == 0x25F4B0u)
			return cbr_ring(src, target, sp, arg, arg1, reg16, reg17, slot);
		if (src == 0x146790 && target == 0x23F1F0)
		{
			// a fresh call to the field-of-view builder must come before every edit
			cbr.fresh = t;
			cbr.armed = slot == 0 && arg == 0;
			wdiag.arm++;
			return;
		}
		if (src == 0x1467E4 && target == 0x2380F0)
		{
			const float k = wf(cbr_focal);
			const bool c1 = cbr.armed && cbr.fresh == t;
			const bool c2 = slot == 0 && arg == sp + 0x30u && wram(arg, 64);
			const bool c3 = ll_r(cbr_desc + 0x30) == 0x00E00280u && ll_r(cbr_desc + 0x34) == 2000 && ll_r(cbr_desc + 0x38) == 1000;
			const bool c4 = (ll_r(cbr_desc + 0x50) & 0xFFFF) == 0 && k > 1.f && k < 10000.f;
			const bool c5 = wf(cbr_lens + 44) == -1.f && wf(cbr_viewport + 44) == -1.f && wf(cbr_proj + 44) == 1.f && wf(cbr_vis + 44) == 1.f;
			const bool c6 = wnear(wf(cbr_lens), k) && wnear(wf(cbr_viewport), k) && wnear(wf(cbr_proj), -k / 2000.f) && wnear(wf(cbr_vis), -k / 640.f);
			const bool c7 = cbr_gameplay();
			const bool valid = c1 && c2 && c3 && c4 && c5 && c6;
			wdiag.apply++;
			wdiag.fail = (c1 ? 0u : 1u) | (c2 ? 0u : 2u) | (c3 ? 0u : 4u) | (c4 ? 0u : 8u) | (c5 ? 0u : 16u) | (c6 ? 0u : 32u) | (c7 ? 0u : 64u);
			cbr_dbg_sp = cpuRegs.GPR.n.sp.UL[0];
			cbr_dbg_arg = cpuRegs.GPR.n.a0.UL[0];
			cbr.armed = false;
			cbr.changed = valid && c7;
			if (cbr.changed)
			{
				for (u32 a : {cbr_lens, cbr_viewport, cbr_proj, cbr_vis})
					wwf(a, wf(a) * wide_k);
				// trial (TC_WIDE_CBR_K=1): also narrow the focal value itself, which the game rebuilds
				// every frame. Hits were landing as if the 4:3 focal were still in use.
				if (cbr_scale_k)
					wwf(cbr_focal, k * wide_k);
				cbr.applied = t;
				wide_cam_frame = t;
			}
			wide_set(cbr.changed, "Cobra");
			return;
		}
		if (target == 0x142854u || target == 0x1428ECu || target == 0x142A00u || target == 0x142C58u)
		{
			if (cbr_rl.open && cbr_rl.site + 8u == target && cbr_rl_n < 40 && wram(cbr_rl.out, 16) && wram(cbr_rl.mat, 64))
			{
				cbr_rl_n++;
				Console.WriteLn("[TC Wide] Cobra ray %u: site=%06X x=%.4f->%.4f y=%.4f out=%.4f,%.4f,%.4f,%.4f matrix row0=%.4f,%.4f,%.4f row2=%.4f,%.4f,%.4f row3=%.2f,%.2f,%.2f changed=%d active=%d",
					cbr_rl_n, cbr_rl.site, cbr_rl.before, cbr_rl.after, cbr_rl.y, wf(cbr_rl.out), wf(cbr_rl.out + 4), wf(cbr_rl.out + 8), wf(cbr_rl.out + 12),
					wf(cbr_rl.mat), wf(cbr_rl.mat + 4), wf(cbr_rl.mat + 8), wf(cbr_rl.mat + 32), wf(cbr_rl.mat + 36), wf(cbr_rl.mat + 40),
					wf(cbr_rl.mat + 48), wf(cbr_rl.mat + 52), wf(cbr_rl.mat + 56), cbr.changed ? 1 : 0, wide_active ? 1 : 0);
			}
			if (cbr_rl.open && cbr_rl.site == 0x1428E4u && target == 0x1428ECu && std::abs(cbr_rl.before) > 0.6f && cbr_sc_on && cbr_sc_shots < 5 && !cbr_sc_frames &&
				cbr_rl.after != cbr_rl.before && wram(cbr_rl.out, 16) && wram(cbr_rl.mat, 64))
			{
				float e[3], u[3], ne = 0, nu = 0;
				for (u32 i = 0; i < 3; i++)
				{
					e[i] = wf(cbr_rl.out + i * 4);
					u[i] = e[i] - (cbr_rl.after - cbr_rl.before) * wf(cbr_rl.mat + i * 4);
					ne += e[i] * e[i];
					nu += u[i] * u[i];
					cbr_sc_c[i] = wf(cbr_rl.mat + 48 + i * 4);
				}
				if (ne > 0 && nu > 0)
				{
					ne = 1.f / std::sqrt(ne);
					nu = 1.f / std::sqrt(nu);
					for (u32 i = 0; i < 3; i++)
					{
						cbr_sc_e[i] = e[i] * ne;
						cbr_sc_u[i] = u[i] * nu;
					}
					if (eeMem)
					{
						cbr_snap.resize(wlim());
						std::memcpy(cbr_snap.data(), eeMem->Main, wlim());
					}
					cbr_sc_shots++;
					cbr_sc_gx = cbr_rl.before;
					cbr_sc_gy = cbr_rl.y;
					cbr_sc_frames = 4;
					cbr_sc_frame_no = 0;
					Console.WriteLn("[TC Wide] Cobra find shot=%u gun x=%.4f camera=%.3f,%.3f,%.3f E=%.4f,%.4f,%.4f U=%.4f,%.4f,%.4f", cbr_sc_shots, cbr_rl.before,
						cbr_sc_c[0], cbr_sc_c[1], cbr_sc_c[2], cbr_sc_e[0], cbr_sc_e[1], cbr_sc_e[2], cbr_sc_u[0], cbr_sc_u[1], cbr_sc_u[2]);
				}
			}
			cbr_rl.open = false;
			return;
		}
		if (target != 0x105EA0)
			return;
		cbr_ray[0]++;
		const u32 off = src == 0x14284C ? 0x30u : src == 0x1428E4 ? 0x40u : (src == 0x1429F8 || src == 0x142C50) ? 0xA0u : 0u;
		if (!off || slot != 0)
			return;
		cbr_ray[1]++;
		cbr_ray_sp = cpuRegs.GPR.n.sp.UL[0];
		cbr_ray_a1 = cpuRegs.GPR.n.a1.UL[0];
		if (arg1 != sp + off || !wram(arg1, 16) || (arg1 & 15u))
			return;
		cbr_ray[2]++;
		const float x = wf(arg1), y = wf(arg1 + 4), z = wf(arg1 + 8);
		cbr_ray_v[0] = x;
		cbr_ray_v[1] = y;
		cbr_ray_v[2] = z;
		if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1.1f || !wnear(z, -2.41421356f))
			return;
		cbr_ray[3]++;
		if (src == 0x142C50 && !wram(reg20, 0x1C))
			return;
		const float base = src == 0x142C50 ? wf(reg20 + 0x14) : x;
		if (!std::isfinite(base) || std::abs(base) > 1.1f)
			return;
		cbr_ray[4]++;
		if (cbr.changed && wide_active)
		{
			cbr_ray[5]++;
			wwf(arg1, x + base * (vn_aim_k - 1.f)); // widen the shot ray to match the camera
		}
		cbr_rl = CbrRayLog{src, plain(cpuRegs.GPR.n.a2.UL[0]), arg, x, wf(arg1), y, true};
	}

	void TcEeHookRun(u32 slot)
	{
		if (slot >= g_tc_ee_hook_count || !eeMem)
			return;
		const u32 pc = g_tc_ee_hooks[slot];
		if (mg == ModGame::VN)
		{
			if (pc == 0x1a0370)
			{
				if (vn_late_on)
					VnLateHook();
			}
			else if (pc == 0x1a0770)
			{
				if (vn_cal_on)
					VnCalHook();
			}
			else if (pc == 0x799D70)
				VnChapterHook();
			else if (wide_req)
				vn_wide_hook(pc);
		}
		else if (wide_req && mg == ModGame::TC4)
			tc4_wide_hook(pc);
		else if (wide_req && mg == ModGame::Cobra)
			cbr_wide_hook(pc);		else if (wide_req && mg == ModGame::TC3)
			tc3_wide_hook(pc);
	}
#define TC_THUNK(n) void tc_thunk_##n() { TcEeHookRun(n); }
	TC_THUNK(0) TC_THUNK(1) TC_THUNK(2) TC_THUNK(3) TC_THUNK(4) TC_THUNK(5)
	TC_THUNK(6) TC_THUNK(7) TC_THUNK(8) TC_THUNK(9) TC_THUNK(10) TC_THUNK(11)
#undef TC_THUNK
} // namespace

void* TcEeHookThunk(u32 slot)
{
	static void (*const table[TC_EE_HOOK_MAX])() = {tc_thunk_0, tc_thunk_1, tc_thunk_2, tc_thunk_3, tc_thunk_4, tc_thunk_5,
		tc_thunk_6, tc_thunk_7, tc_thunk_8, tc_thunk_9, tc_thunk_10, tc_thunk_11};
	return reinterpret_cast<void*>(table[slot < TC_EE_HOOK_MAX ? slot : 0]);
}

static void TcWide_GameStart()
{
	wide_req = wide_active = false;
	g_tc_hd_hud.store(false, std::memory_order_relaxed);
	wide_tick = wide_cam_frame = 0;
	cbr = CbrWide{};
	wdiag = WideDiag{};
	const char* role = std::getenv("TC_LINK_ROLE");
	if ((role && *role) || !mods_env("TC_WIDE"))
		return; // one copy only: the link versions keep their 4:3 halves
	if (mg == ModGame::TC4)
		for (u32 pc : {0x1a80b0u, 0x26e3d0u})
			TcEeHookAdd(pc);
	else if (mg == ModGame::VN)
		for (u32 pc : {0x1775C0u, 0x178940u, 0x197CB0u, 0x17B230u, 0x193350u, 0x17A640u, 0x17B0F4u, 0x178DD8u, 0x1B5404u})
			TcEeHookAdd(pc);
	else if (mg == ModGame::Cobra)
		for (u32 pc : {0x23F1F0u, 0x2380F0u, 0x105EA0u, 0x274230u, 0x25F4B0u, 0x142854u, 0x1428ECu, 0x142A00u, 0x142C58u, 0x247340u, 0x1C4B90u})
			TcEeHookAdd(pc);
	else if (mg == ModGame::TC3)
		for (u32 pc : {0x20dfa0u, 0x202900u, 0x20a590u, 0x209e40u})
			TcEeHookAdd(pc);
	else
		return;
	vn_cam_k = wide_envf("TC_WIDE_CAM", 1.0f / wide_k, 0.5f, 3.0f);
	vn_aim_k = wide_envf("TC_WIDE_AIM", 1.0f / wide_k, 0.5f, 3.0f);
	vn_hud_k = wide_envf("TC_WIDE_HUD", (1.0f - wide_k) * 0.5f, -1.0f, 1.0f);
	{
		const char* h = std::getenv("TC_WIDE_HUD_FIX");
		wide_hud_fix = !(h && h[0] == '0');
		g_tc4_wide_hud.store(false, std::memory_order_relaxed);
		g_tc3_wide.store(false, std::memory_order_relaxed);
		// (this used to test wide_req, which is only set further down, so the fingerprints were never taken)
		g_cbr_probe.store(false, std::memory_order_relaxed);
		g_cbr_wide_req.store(mg == ModGame::Cobra && wide_hud_fix, std::memory_order_relaxed);
		g_tc4_wide_req.store((mg == ModGame::TC4 || mg == ModGame::TC3 || mg == ModGame::Cobra) && wide_hud_fix, std::memory_order_relaxed);
	}
	cbr_scale_k = mods_env("TC_WIDE_CBR_K");
	{
		const char* t = std::getenv("TC_WIDE_TEST");
		cbr_test = (t && *t) ? static_cast<u32>(std::atoi(t)) : 0u;
		vn_hud_edges = !(cbr_test & 1024u);
		cbr_ring_skip = cbr_test & 3u;
		cbr_sc_on = (cbr_test & 16u) != 0;
	}
	if (mg == ModGame::Cobra)
		Console.WriteLn("[TC Wide] Cobra trial values: aim=%.4f focal_follows_camera=%d", vn_aim_k, cbr_scale_k ? 1 : 0);
	{
		// HD HUD: on with the true 16:9 view unless TC_HD_HUD=0
		const char* hd = std::getenv("TC_HD_HUD");
		g_tc_hd_hud.store(!(hd && hd[0] == '0'), std::memory_order_relaxed);
		if (g_tc_hd_hud.load(std::memory_order_relaxed))
			Console.WriteLn(Color_StrongGreen, "[TC HD HUD] on: small flat pictures are drawn from enlarged copies.");
	}
	wide_req = true;
	Console.WriteLn(Color_StrongGreen, "[TC Wide] True 16:9 view requested (first pass; HUD and menus are not redrawn).");
}

static void TcWide_Tick()
{
	if (!wide_req)
		return;
	wide_tick++;
	g_tc4_tick.store(wide_tick, std::memory_order_relaxed);
	if (mg == ModGame::Cobra)
		cbr_scan();
	// first-pass check-up for Vampire Night: every 10 seconds, how often each step ran
	if (mg == ModGame::VN && wdiag.shown < 30 && (wide_tick % 600) == 0)
	{
		wdiag.shown++;
		const u32 g = vn_gp & 0x1FFFFFFFu;
		const bool gok = g > 0x100000u && g < LL_RAM;
		Console.WriteLn("[TC Wide] check (Vampire Night): camera=%u layout=%u shot_ray=%u sight=%u tracer_move=%u flash=%u tracer_point=%u sprites=%u last_shot_x=%.4f focal=%.4f gun=%04X "
						"xscale=%.5f yscale=%.5f screen=%.2fx%.2f origin=%.2f,%.2f layout=%.2fx%.2f using cam=%.4f aim=%.4f hud=%.4f culling=%u hooks=%u hud left/middle/right=%u/%u/%u screen_mode=%u flag=%08X",
			vn_wd[0], vn_wd[1], vn_wd[2], vn_wd[3], vn_wd[4], vn_wd[5], vn_wd[6], vn_wd[7], vn_wd_x,
			wf((0x2076C0u)), static_cast<unsigned>(ll_r(0x425dd0) & 0xFFFF),
			wf(0x215b50), wf(0x215b54), gok ? wf(g - 0x7d10) : 0.f, gok ? wf(g - 0x7d0c) : 0.f, gok ? wf(g - 0x74ac) : 0.f, gok ? wf(g - 0x74a8) : 0.f,
			gok ? wf(g - 0x7490) : 0.f, gok ? wf(g - 0x748c) : 0.f, vn_cam_k, vn_aim_k, vn_hud_k, vn_cull_n, g_tc_ee_hook_count, vn_place_n[0], vn_place_n[1], vn_place_n[2], static_cast<unsigned>(vn_screen_mode), ll_r(0x207760));
		vn_cull_n = vn_place_n[0] = vn_place_n[1] = vn_place_n[2] = 0;
		for (u32& c : vn_wd)
			c = 0;
	}
	// Cobra's shot-ray step, every 10 seconds while the wide view is on
	if (mg == ModGame::Cobra && wide_active && wdiag.shown < 40 && (wide_tick % 600) == 0)
	{
		wdiag.shown++;
		Console.WriteLn("[TC Wide] check (Cobra aim): calls=%u known_caller=%u address_ok=%u values_ok=%u base_ok=%u widened=%u sp=%08X a1=%08X ray=%.4f,%.4f,%.4f camera_lens=%.3f",
			cbr_ray[0], cbr_ray[1], cbr_ray[2], cbr_ray[3], cbr_ray[4], cbr_ray[5], cbr_ray_sp, cbr_ray_a1, cbr_ray_v[0], cbr_ray_v[1], cbr_ray_v[2], wf(cbr_lens));
		// check-up: the game's whole set of view tables, twice, so the ones built from each other can be compared
		static u32 cbr_dumps = 0;
		if (cbr_ray[5] && cbr_dumps < 2)
		{
			cbr_dumps++;
			for (u32 a : {0xBC6100u, 0xBC6140u, 0xBC6180u, 0xBC6480u, 0xBC6780u, 0xBC6A80u, 0xBC6D80u, 0xBC7080u, 0xBC7380u, 0xBC7680u, 0xBC7980u, 0xBC7C80u, 0xBC7F80u})
				Console.WriteLn("[TC Wide] Cobra table %06X: %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g", a,
					wf(a), wf(a + 4), wf(a + 8), wf(a + 12), wf(a + 16), wf(a + 20), wf(a + 24), wf(a + 28),
					wf(a + 32), wf(a + 36), wf(a + 40), wf(a + 44), wf(a + 48), wf(a + 52), wf(a + 56), wf(a + 60));
		}
		Console.WriteLn("[TC Wide] check (Cobra shapes): cursor=%u/%u rim=%u strips=%u/%u/%u/%u skip=%u last cursor c=%.1f,%.1f uv=%.2f,%.2f quarter c=%.1f,%.1f uv=%.2f,%.2f rim c=%.1f,%.1f p=%.1f,%.1f",
			cbr_ring_n[0], cbr_ring_n[1], cbr_ring_n[2], cbr_ring_n[3], cbr_ring_n[4], cbr_ring_n[5], cbr_ring_n[6], cbr_ring_skip,
			cbr_ring_last[0][0], cbr_ring_last[0][1], cbr_ring_last[0][2], cbr_ring_last[0][3], cbr_ring_last[1][0], cbr_ring_last[1][1], cbr_ring_last[1][2], cbr_ring_last[1][3],
			cbr_ring_last[2][0], cbr_ring_last[2][1], cbr_ring_last[2][2], cbr_ring_last[2][3]);
		Console.WriteLn("[TC Wide] check (Cobra effects): drawer A seen=%u widened=%u width=%.1f, drawer B seen=%u widened=%u width=%.1f, test=%u",
			cbr_fx_n[0], cbr_fx_n[2], cbr_fx_w[0], cbr_fx_n[1], cbr_fx_n[3], cbr_fx_w[1], cbr_test);
		Console.WriteLn("[TC Wide] check (Cobra effect engine): calls=%u object=%08X lens=%.3f values=%.3f,%.3f,%.3f,%.3f", cbr_eng_n, cbr_eng_obj,
			cbr_eng_v[0], cbr_eng_v[1], cbr_eng_v[2], cbr_eng_v[3], cbr_eng_v[4]);
		if (cbr_eng_obj && wram(cbr_eng_obj, 0x80))
			Console.WriteLn("[TC Wide] Cobra effect engine object: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g",
				wf(cbr_eng_obj), wf(cbr_eng_obj + 4), wf(cbr_eng_obj + 8), wf(cbr_eng_obj + 12), wf(cbr_eng_obj + 16), wf(cbr_eng_obj + 20), wf(cbr_eng_obj + 24), wf(cbr_eng_obj + 28),
				wf(cbr_eng_obj + 32), wf(cbr_eng_obj + 36), wf(cbr_eng_obj + 40), wf(cbr_eng_obj + 44), wf(cbr_eng_obj + 48), wf(cbr_eng_obj + 52), wf(cbr_eng_obj + 56), wf(cbr_eng_obj + 60),
				wf(cbr_eng_obj + 64), wf(cbr_eng_obj + 68), wf(cbr_eng_obj + 72), wf(cbr_eng_obj + 76), wf(cbr_eng_obj + 80), wf(cbr_eng_obj + 84), wf(cbr_eng_obj + 88), wf(cbr_eng_obj + 92));
		cbr_eng_n = 0;
		for (u32& c : cbr_fx_n)
			c = 0;
		for (u32& c : cbr_ring_n)
			c = 0;
		for (u32& c : cbr_ray)
			c = 0;
	}
	// first-pass check-up: every 5 seconds while the wide view is asked for but not showing (TC4, Cobra)
	if (mg != ModGame::VN && mg != ModGame::TC3 && !wide_active && wdiag.shown < 24 && (wide_tick % 300) == 0)
	{
		wdiag.shown++;
		if (mg == ModGame::Cobra)
			Console.WriteLn("[TC Wide] check (Cobra): hooks=%u calls=%u gp_other=%u builder=%u camera=%u failed=0x%02X sp=%08X arg=%08X life=%u slot=%u focal=%.3f desc=%08X/%u/%u/%04X lens=%.3f/%.1f view=%.3f/%.1f proj=%.5f/%.1f vis=%.5f/%.1f",
				g_tc_ee_hook_count, wdiag.calls, wdiag.badgp, wdiag.arm, wdiag.apply, wdiag.fail, cbr_dbg_sp, cbr_dbg_arg, ll_r(0x59bb60), ll_r(cbr_slot), wf(cbr_focal),
				ll_r(cbr_desc + 0x30), ll_r(cbr_desc + 0x34), ll_r(cbr_desc + 0x38), ll_r(cbr_desc + 0x50) & 0xFFFF,
				wf(cbr_lens), wf(cbr_lens + 44), wf(cbr_viewport), wf(cbr_viewport + 44), wf(cbr_proj), wf(cbr_proj + 44), wf(cbr_vis), wf(cbr_vis + 44));
		else
		{
			const u32 st = ll_r(0x5acd1c);
			const bool ok = st >= 0x100000u && st <= LL_RAM - 0x227cu;
			Console.WriteLn("[TC Wide] check (TC4): hooks=%u code_ok=%d calls=%u other_caller=%u camera=%u failed=0x%02X state=%08X stage=%u area=%u phase=%u proj20=%.4f proj44=%.1f view44=%.1f",
				g_tc_ee_hook_count, tc4_code_ok() ? 1 : 0, wdiag.calls, wdiag.badsrc, wdiag.apply, wdiag.fail, st,
				ok ? ll_r(st + 0x2260) : 0, ok ? ll_r(st + 0x2264) : 0, ok ? ll_r(st + 0x2268) : 0,
				wf(0xa2d380 + 20), wf(0xa2d380 + 44), wf(0xa2dc80 + 44));
		}
		wdiag.calls = wdiag.badsrc = wdiag.badgp = wdiag.arm = wdiag.apply = 0;
	}
	if (mg == ModGame::TC3)
	{
		const bool ok = tc3_code_ok();
		wide_set(ok && tc3_game_view(), "Time Crisis 3");
		if (wdiag.shown < 60 && (wide_tick % 600) == 0)
		{
			wdiag.shown++;
			const u32 ptr = ll_r(0x187d960 - TC3_D);
			Console.WriteLn("[TC Wide] check (Time Crisis 3): code_ok=%d wide=%d flags=%08X scene=%X camera=%u shot_ray=%u impact=%u lens=%.2f ray_calls=%u readable=%u last a1=%08X z=%08X x=%.4f other_callers=%u last=%06X",
				ok ? 1 : 0, wide_active ? 1 : 0, ll_r(0x1df5674 - TC3_D), (ptr >= 0x100000u && ptr <= 0x1fffffcu) ? ll_r(ptr) : 0u,
				tc3_n[0], tc3_n[1], tc3_n[2], wf(0x1dd1594 - TC3_D), tc3_ray[0], tc3_ray[1], tc3_ray_a1, tc3_ray_z, tc3_ray_x, tc3_ray_other, tc3_ray_other_src);
			tc3_ray_other = 0;
			tc3_n[0] = tc3_n[1] = tc3_n[2] = 0;
			tc3_ray[0] = tc3_ray[1] = 0;
		}
	}
	if (mg == ModGame::TC4 && wide_active)
	{
		const u32 state = ll_r(0x5acd1c);
		const bool game = state >= 0x100000u && state <= LL_RAM - 0x227cu && ll_r(state + 0x21f0) == 0x282470 &&
			tc4_game_view(ll_r(state + 0x2260), ll_r(state + 0x2264), ll_r(state + 0x2268));
		if (!game || wide_tick > wide_cam_frame + 6)
			wide_set(false, "Time Crisis 4");
	}
	else if (mg == ModGame::Cobra)
	{
		// the game can repeat the last field while it pauses camera updates: bridge short gaps only
		const bool recent = cbr.changed && wide_tick >= cbr.applied && wide_tick - cbr.applied <= 12 && cbr_gameplay();
		if (wide_tick < cbr.applied || (wide_tick - cbr.applied > 2 && !recent))
		{
			cbr.armed = cbr.changed = false;
			wide_set(false, "Cobra");
		}
	}
	// The picture always fills a 16:9 screen in this mode. Vampire Night is wide throughout; in the other
	// two the 3D camera is wide while playing, and titles, menus and movies are simply stretched.
	const AspectRatioType want = AspectRatioType::R16_9;
	if (EmuConfig.CurrentAspectRatio != want)
		EmuConfig.CurrentAspectRatio = want;
}
