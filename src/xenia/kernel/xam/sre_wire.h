#pragma once

// Wire formats shared by the emulator's ServerRE stub mode and destiny_re/server.
//
// This header is deliberately standalone (no RPCS3 includes) so that synthetic
// test clients can be built against exactly the code the emulator uses.
//
// TCP funnel
//   Every redirected stream connection goes to <stub address>:<stub tcp port>.
//   The emulator sends one ASCII line before any game byte:
//
//       "SRE1 TCP <orig_ipv4> <orig_port> <hostname|-> <lv2_socket_id>\n"
//
//   After that line the stream is exactly what the game wrote/reads.
//
// UDP funnel
//   Every redirected datagram goes to <stub address>:<stub udp port> and is
//   prefixed with a header. The server answers with the same header layout,
//   carrying the address the reply should appear to come from; the emulator
//   strips it and reports that address to the game as the datagram source.
//
//       off  len  field
//       0    4    magic "SRU1"
//       4    4    IPv4 address, network byte order (emu->srv: original destination,
//                 srv->emu: apparent source)
//       8    2    UDP port, big endian (same meaning as the address)
//       10   2    lv2 socket id, big endian (0 in server replies)
//       12   1    hostname length N (0..255; 0 in server replies)
//       13   N    hostname last resolved to that address (ASCII, not terminated)
//       13+N ...  payload

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace server_re::wire
{
	constexpr char tcp_magic[] = "SRE1";
	constexpr unsigned char udp_magic[4] = {'S', 'R', 'U', '1'};
	constexpr std::size_t udp_fixed_header = 13;
	constexpr std::size_t udp_max_header = udp_fixed_header + 255;

	inline std::string ipv4_to_string(const unsigned char ip[4])
	{
		char buf[20];
		std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
		return buf;
	}

	// Hostnames travel inside a space separated line and a length-prefixed field: keep them tame.
	inline std::string sanitize_host(const std::string& host)
	{
		std::string out;
		out.reserve(host.size());
		for (const char c : host)
		{
			if (out.size() >= 253)
				break;
			const unsigned char u = static_cast<unsigned char>(c);
			out += (u > 0x20 && u < 0x7f) ? c : '_';
		}
		return out;
	}

	inline std::string tcp_preamble(const unsigned char ip[4], std::uint16_t port, const std::string& host, int sock_id)
	{
		const std::string h = sanitize_host(host);
		std::string out = tcp_magic;
		out += " TCP ";
		out += ipv4_to_string(ip);
		out += ' ';
		out += std::to_string(port);
		out += ' ';
		out += h.empty() ? std::string("-") : h;
		out += ' ';
		out += std::to_string(sock_id);
		out += '\n';
		return out;
	}

	inline void udp_encap(std::vector<std::uint8_t>& out, const unsigned char ip[4], std::uint16_t port, std::uint16_t sock_id,
		const std::string& host, const std::uint8_t* data, std::size_t len)
	{
		const std::string h = sanitize_host(host);
		out.clear();
		out.reserve(udp_fixed_header + h.size() + len);
		out.insert(out.end(), udp_magic, udp_magic + 4);
		out.insert(out.end(), ip, ip + 4);
		out.push_back(static_cast<std::uint8_t>(port >> 8));
		out.push_back(static_cast<std::uint8_t>(port & 0xff));
		out.push_back(static_cast<std::uint8_t>(sock_id >> 8));
		out.push_back(static_cast<std::uint8_t>(sock_id & 0xff));
		out.push_back(static_cast<std::uint8_t>(h.size()));
		out.insert(out.end(), h.begin(), h.end());
		if (len)
		{
			out.insert(out.end(), data, data + len);
		}
	}

	// Returns the payload offset (>= udp_fixed_header) when buf starts with a valid header, 0 otherwise.
	inline std::size_t udp_decap(const std::uint8_t* buf, std::size_t len, unsigned char ip[4], std::uint16_t& port)
	{
		if (len < udp_fixed_header || std::memcmp(buf, udp_magic, 4) != 0)
		{
			return 0;
		}

		const std::size_t off = udp_fixed_header + buf[12];
		if (off > len)
		{
			return 0;
		}

		std::memcpy(ip, buf + 4, 4);
		port = static_cast<std::uint16_t>((buf[8] << 8) | buf[9]);
		return off;
	}
} // namespace server_re::wire
