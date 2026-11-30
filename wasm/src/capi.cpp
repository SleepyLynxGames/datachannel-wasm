/**
 * Copyright (c) 2017-2022 Paul-Louis Ageneau
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

// Implementation of the C API in rtc/rtc.h on top of rtc::PeerConnection and rtc::DataChannel. See rtc/rtc.h for what
// is supported.
//
// Peers and channels share one id space, like in libdatachannel, so rtcSetUserPointer() can take either. Callbacks are
// registered once on the C++ objects and look the record up by id, because the browser can report something after the
// record is gone. Exceptions are not enabled in the Emscripten build by default, so nothing here throws or catches,
// and only the non-throwing paths of the C++ wrappers are used: PeerConnection::create(), and calls on a peer only
// while it is open.

#include "rtc/rtc.h"
#include "rtc/rtc.hpp"

#include <emscripten/emscripten.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

struct PeerRec {
	int id = 0;
	std::unique_ptr<rtc::PeerConnection> pc;
	bool closed = false;
	void *user = nullptr;

	rtcDescriptionCallbackFunc onDescription = nullptr;
	rtcCandidateCallbackFunc onCandidate = nullptr;
	rtcStateChangeCallbackFunc onState = nullptr;
	rtcGatheringStateCallbackFunc onGathering = nullptr;
	rtcDataChannelCallbackFunc onDataChannel = nullptr;

	// Incoming channels that arrived before the data channel callback was set, handed over when it is.
	std::vector<int> unclaimedChannels;
};

struct ChannelRec {
	int id = 0;
	std::shared_ptr<rtc::DataChannel> dc;
	bool closed = false;
	void *user = nullptr;

	rtcOpenCallbackFunc onOpen = nullptr;
	rtcClosedCallbackFunc onClosed = nullptr;
	rtcErrorCallbackFunc onError = nullptr;
	rtcMessageCallbackFunc onMessage = nullptr;
	rtcBufferedAmountLowCallbackFunc onBufferedLow = nullptr;

	// Messages that arrived on an incoming channel before its message callback was first set. Anything else that
	// arrives without a message callback is dropped, so that only channels the application never looked at queue.
	bool buffering = false;
	std::vector<rtc::message_variant> pending;
};

int g_nextId = 1;
std::unordered_map<int, std::unique_ptr<PeerRec>> g_peers;
std::unordered_map<int, std::unique_ptr<ChannelRec>> g_channels;

PeerRec *findPeer(int id) {
	auto it = g_peers.find(id);
	return it == g_peers.end() ? nullptr : it->second.get();
}

ChannelRec *findChannel(int id) {
	auto it = g_channels.find(id);
	return it == g_channels.end() ? nullptr : it->second.get();
}

// A record deleted from inside one of the callbacks below owns the C++ object that is calling out at that moment, so
// it is only destroyed once control is back in the browser.
int g_callbackDepth = 0;
bool g_reapScheduled = false;
std::vector<std::unique_ptr<PeerRec>> g_deadPeers;
std::vector<std::unique_ptr<ChannelRec>> g_deadChannels;

struct CallbackScope {
	CallbackScope() { ++g_callbackDepth; }
	~CallbackScope() { --g_callbackDepth; }
	CallbackScope(const CallbackScope &) = delete;
	CallbackScope &operator=(const CallbackScope &) = delete;
};

// Closes what the record owns now, like a deletion outside a callback does, while keeping the object alive.
void closeRecord(PeerRec &rec) { rec.pc->close(); }
void closeRecord(ChannelRec &rec) { rec.dc->close(); }

void reap(void *) {
	g_reapScheduled = false;
	g_deadPeers.clear();
	g_deadChannels.clear();
}

template <typename Rec>
bool eraseRecord(std::unordered_map<int, std::unique_ptr<Rec>> &records,
                 std::vector<std::unique_ptr<Rec>> &dead, int id) {
	auto it = records.find(id);
	if (it == records.end())
		return false;

	if (g_callbackDepth > 0) {
		closeRecord(*it->second);
		dead.push_back(std::move(it->second));
		if (!g_reapScheduled) {
			g_reapScheduled = true;
			emscripten_async_call(reap, nullptr, 0);
		}
	}
	records.erase(it);
	return true;
}

void deliver(ChannelRec &ch, const rtc::message_variant &message) {
	if (!ch.onMessage)
		return;

	// Strings are reported with a negative size, -(length + 1), like libdatachannel does.
	if (const rtc::string *text = std::get_if<rtc::string>(&message)) {
		ch.onMessage(ch.id, text->c_str(), -static_cast<int>(text->size()) - 1, ch.user);
	} else {
		const rtc::binary &bytes = std::get<rtc::binary>(message);
		ch.onMessage(ch.id, reinterpret_cast<const char *>(bytes.data()),
		             static_cast<int>(bytes.size()), ch.user);
	}
}

// The channel starts with its peer's user pointer, like in libdatachannel.
int registerChannel(std::shared_ptr<rtc::DataChannel> dc, bool incoming, void *user) {
	int id = g_nextId++;
	auto rec = std::make_unique<ChannelRec>();
	rec->id = id;
	rec->dc = dc;
	rec->buffering = incoming;
	rec->user = user;

	dc->onOpen([id]() {
		CallbackScope scope;
		ChannelRec *ch = findChannel(id);
		if (ch && ch->onOpen)
			ch->onOpen(id, ch->user);
	});
	dc->onClosed([id]() {
		CallbackScope scope;
		ChannelRec *ch = findChannel(id);
		if (!ch)
			return;
		ch->closed = true;
		if (ch->onClosed)
			ch->onClosed(id, ch->user);
	});
	dc->onError([id](std::string error) {
		CallbackScope scope;
		ChannelRec *ch = findChannel(id);
		if (ch && ch->onError)
			ch->onError(id, error.c_str(), ch->user);
	});
	dc->onMessage([id](rtc::message_variant message) {
		CallbackScope scope;
		ChannelRec *ch = findChannel(id);
		if (!ch)
			return;
		if (!ch->onMessage) {
			if (ch->buffering)
				ch->pending.push_back(std::move(message));
			return;
		}
		deliver(*ch, message);
	});
	dc->onBufferedAmountLow([id]() {
		CallbackScope scope;
		ChannelRec *ch = findChannel(id);
		if (ch && ch->onBufferedLow)
			ch->onBufferedLow(id, ch->user);
	});

	g_channels[id] = std::move(rec);
	return id;
}

int copyString(const std::string &s, char *buffer, int size) {
	int needed = static_cast<int>(s.size()) + 1;
	if (!buffer)
		return needed;
	if (size < needed)
		return RTC_ERR_TOO_SMALL;

	std::memcpy(buffer, s.c_str(), static_cast<size_t>(needed));
	return needed;
}

std::string percentDecode(const std::string &s) {
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
		    std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
			out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
			i += 2;
		} else {
			out.push_back(s[i]);
		}
	}
	return out;
}

// Parses an ICE server URL like libdatachannel does, [scheme:][//][user[:pass]@]host[:port][?transport=...] with the
// scheme defaulting to stun, so that the same strings work in both. Returns nothing for what libdatachannel rejects, for
// TURN without both credentials, which browsers reject, and for a port that is not a plain number up to 65535, which
// libdatachannel parses leniently. The browser then gets a normalised URL from
// rtc::PeerConnection, with the credentials apart from it.
std::optional<rtc::IceServer> parseIceServer(const std::string &url) {
	using RelayType = rtc::IceServer::RelayType;
	const size_t npos = std::string::npos;

	std::string scheme = "stun";
	size_t pos = 0;
	size_t schemeEnd = url.find_first_of(":.@/?#");
	if (schemeEnd != npos && schemeEnd > 0 && url[schemeEnd] == ':') {
		scheme = url.substr(0, schemeEnd);
		pos = schemeEnd + 1;
	}
	for (int i = 0; i < 2 && pos < url.size() && url[pos] == '/'; ++i)
		++pos;

	std::string username, password;
	size_t at = url.find('@', pos);
	if (at != npos) {
		std::string userinfo = url.substr(pos, at - pos);
		size_t colon = userinfo.find(':');
		username = percentDecode(userinfo.substr(0, colon));
		if (colon != npos)
			password = percentDecode(userinfo.substr(colon + 1));
		pos = at + 1;
	}

	size_t hostEnd = std::min(url.find_first_of(":/?#", pos), url.size());
	std::string hostname = percentDecode(url.substr(pos, hostEnd - pos));
	if (hostname.empty())
		return std::nullopt;

	std::string service;
	if (hostEnd < url.size() && url[hostEnd] == ':') {
		size_t serviceEnd = std::min(url.find_first_of("/?#", hostEnd + 1), url.size());
		service = url.substr(hostEnd + 1, serviceEnd - hostEnd - 1);
	}

	std::string query;
	size_t queryStart = url.find_first_of("?#", hostEnd);
	if (queryStart != npos && url[queryStart] == '?')
		query = url.substr(queryStart + 1, url.find('#', queryStart) - queryStart - 1);

	bool turn = true;
	RelayType relayType = RelayType::TurnUdp;
	if (scheme == "stun" || scheme == "STUN")
		turn = false;
	else if (scheme == "turns" || scheme == "TURNS")
		relayType = RelayType::TurnTls;
	else if (scheme != "turn" && scheme != "TURN")
		return std::nullopt;

	if (query.find("transport=udp") != npos)
		relayType = RelayType::TurnUdp;
	if (query.find("transport=tcp") != npos)
		relayType = RelayType::TurnTcp;
	if (query.find("transport=tls") != npos)
		relayType = RelayType::TurnTls;

	if (service.empty())
		service = relayType == RelayType::TurnTls ? "5349" : "3478";
	if (service.size() > 5 || service.find_first_not_of("0123456789") != npos)
		return std::nullopt;
	unsigned long port = std::stoul(service);
	if (port > 65535)
		return std::nullopt;

	if (!turn)
		return rtc::IceServer(hostname, static_cast<uint16_t>(port));
	if (username.empty() || password.empty())
		return std::nullopt;
	return rtc::IceServer(hostname, static_cast<uint16_t>(port), username, password, relayType);
}

} // namespace

extern "C" {

void rtcSetUserPointer(int id, void *ptr) {
	if (PeerRec *peer = findPeer(id))
		peer->user = ptr;
	else if (ChannelRec *ch = findChannel(id))
		ch->user = ptr;
}

void *rtcGetUserPointer(int id) {
	if (PeerRec *peer = findPeer(id))
		return peer->user;
	if (ChannelRec *ch = findChannel(id))
		return ch->user;
	return nullptr;
}

int rtcCreatePeerConnection(const rtcConfiguration *config) {
	if (!config)
		return RTC_ERR_INVALID;

	if (config->iceServersCount > 0 && !config->iceServers)
		return RTC_ERR_INVALID;

	rtc::Configuration rtcConfig;
	for (int i = 0; i < config->iceServersCount; ++i) {
		if (!config->iceServers[i])
			return RTC_ERR_INVALID;
		std::optional<rtc::IceServer> server = parseIceServer(config->iceServers[i]);
		if (!server)
			return RTC_ERR_INVALID;
		rtcConfig.iceServers.push_back(std::move(*server));
	}
	if (config->iceTransportPolicy == RTC_TRANSPORT_POLICY_RELAY)
		rtcConfig.iceTransportPolicy = rtc::TransportPolicy::Relay;

	std::unique_ptr<rtc::PeerConnection> pc = rtc::PeerConnection::create(rtcConfig);
	if (!pc)
		return RTC_ERR_FAILURE;

	int id = g_nextId++;
	auto rec = std::make_unique<PeerRec>();
	rec->id = id;
	rec->pc = std::move(pc);

	rec->pc->onLocalDescription([id](const rtc::Description &description) {
		CallbackScope scope;
		PeerRec *peer = findPeer(id);
		if (!peer || !peer->onDescription)
			return;
		std::string sdp = std::string(description);
		std::string type = description.typeString();
		peer->onDescription(id, sdp.c_str(), type.c_str(), peer->user);
	});
	rec->pc->onLocalCandidate([id](const rtc::Candidate &candidate) {
		CallbackScope scope;
		PeerRec *peer = findPeer(id);
		if (!peer || !peer->onCandidate)
			return;
		std::string text = candidate.candidate();
		std::string mid = candidate.mid();
		peer->onCandidate(id, text.c_str(), mid.c_str(), peer->user);
	});
	rec->pc->onStateChange([id](rtc::PeerConnection::State state) {
		CallbackScope scope;
		PeerRec *peer = findPeer(id);
		if (peer && peer->onState)
			peer->onState(id, static_cast<rtcState>(static_cast<int>(state)), peer->user);
	});
	rec->pc->onGatheringStateChange([id](rtc::PeerConnection::GatheringState state) {
		CallbackScope scope;
		PeerRec *peer = findPeer(id);
		if (peer && peer->onGathering)
			peer->onGathering(id, static_cast<rtcGatheringState>(static_cast<int>(state)),
			                  peer->user);
	});
	rec->pc->onDataChannel([id](std::shared_ptr<rtc::DataChannel> dc) {
		CallbackScope scope;
		PeerRec *peer = findPeer(id);
		if (!peer)
			return;
		int dcId = registerChannel(std::move(dc), true, peer->user);
		if (!peer->onDataChannel) {
			peer->unclaimedChannels.push_back(dcId);
			return;
		}
		peer->onDataChannel(id, dcId, peer->user);
	});

	g_peers[id] = std::move(rec);
	return id;
}

int rtcClosePeerConnection(int pc) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	if (!peer->closed) {
		peer->closed = true;
		peer->pc->close();
	}
	return RTC_ERR_SUCCESS;
}

int rtcDeletePeerConnection(int pc) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	std::vector<int> unclaimed = std::move(peer->unclaimedChannels);
	eraseRecord(g_peers, g_deadPeers, pc);
	for (int dc : unclaimed)
		eraseRecord(g_channels, g_deadChannels, dc);
	return RTC_ERR_SUCCESS;
}

int rtcSetLocalDescriptionCallback(int pc, rtcDescriptionCallbackFunc cb) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	peer->onDescription = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetLocalCandidateCallback(int pc, rtcCandidateCallbackFunc cb) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	peer->onCandidate = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetStateChangeCallback(int pc, rtcStateChangeCallbackFunc cb) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	peer->onState = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetGatheringStateChangeCallback(int pc, rtcGatheringStateCallbackFunc cb) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	peer->onGathering = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetDataChannelCallback(int pc, rtcDataChannelCallbackFunc cb) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	peer->onDataChannel = cb;

	// Hand over the channels that arrived before. The callback may delete the peer or clear itself, so the record is
	// looked up again for every channel; what is left goes back to the list, or is deleted with the peer.
	if (cb && !peer->unclaimedChannels.empty()) {
		std::vector<int> channels = std::move(peer->unclaimedChannels);
		peer->unclaimedChannels.clear();
		for (auto it = channels.begin(); it != channels.end(); ++it) {
			peer = findPeer(pc);
			if (!peer) {
				for (; it != channels.end(); ++it)
					eraseRecord(g_channels, g_deadChannels, *it);
				break;
			}
			if (!peer->onDataChannel) {
				peer->unclaimedChannels.insert(peer->unclaimedChannels.begin(), it, channels.end());
				break;
			}
			// Like at arrival, the channel takes the peer's user pointer as it is when the channel is handed over.
			if (ChannelRec *ch = findChannel(*it))
				ch->user = peer->user;
			peer->onDataChannel(pc, *it, peer->user);
		}
	}
	return RTC_ERR_SUCCESS;
}

int rtcSetRemoteDescription(int pc, const char *sdp, const char *type) {
	PeerRec *peer = findPeer(pc);
	if (!peer || !sdp || !type || peer->closed)
		return RTC_ERR_INVALID;

	// The browser throws on any other type.
	std::string typeString(type);
	if (typeString != "offer" && typeString != "answer" && typeString != "pranswer" &&
	    typeString != "rollback")
		return RTC_ERR_INVALID;

	peer->pc->setRemoteDescription(rtc::Description(std::string(sdp), std::move(typeString)));
	return RTC_ERR_SUCCESS;
}

int rtcAddRemoteCandidate(int pc, const char *cand, const char *mid) {
	PeerRec *peer = findPeer(pc);
	if (!peer || !cand || peer->closed)
		return RTC_ERR_INVALID;

	peer->pc->addRemoteCandidate(rtc::Candidate(std::string(cand), std::string(mid ? mid : "")));
	return RTC_ERR_SUCCESS;
}

int rtcGetMaxDataChannelStream(int pc) {
	PeerRec *peer = findPeer(pc);
	if (!peer)
		return RTC_ERR_INVALID;
	return peer->pc->maxDataChannelId();
}

int rtcCreateDataChannel(int pc, const char *label) {
	return rtcCreateDataChannelEx(pc, label, nullptr);
}

int rtcCreateDataChannelEx(int pc, const char *label, const rtcDataChannelInit *init) {
	PeerRec *peer = findPeer(pc);
	if (!peer || peer->closed)
		return RTC_ERR_INVALID;
	if (init && init->negotiated && !init->manualStream)
		return RTC_ERR_INVALID;
	// Browsers only let the application choose the stream of a negotiated channel.
	if (init && init->manualStream && !init->negotiated)
		return RTC_ERR_INVALID;

	rtc::DataChannelInit options;
	if (init) {
		if (init->protocol)
			options.protocol = init->protocol;
		if (init->negotiated) {
			options.negotiated = true;
			options.id = init->stream;
		}
		options.reliability.unordered = init->reliability.unordered;
		if (init->reliability.unreliable) {
			// Only one of the two may be set, the lifetime takes precedence like in libdatachannel.
			if (init->reliability.maxPacketLifeTime)
				options.reliability.maxPacketLifeTime =
				    std::chrono::milliseconds(init->reliability.maxPacketLifeTime);
			else
				options.reliability.maxRetransmits = init->reliability.maxRetransmits;
		}
	}

	std::shared_ptr<rtc::DataChannel> dc =
	    peer->pc->createDataChannel(label ? label : "", options);
	if (!dc)
		return RTC_ERR_FAILURE;
	return registerChannel(std::move(dc), false, peer->user);
}

int rtcDeleteDataChannel(int dc) {
	if (!eraseRecord(g_channels, g_deadChannels, dc))
		return RTC_ERR_INVALID;
	return RTC_ERR_SUCCESS;
}

int rtcDelete(int id) { return rtcDeleteDataChannel(id); }

int rtcSetOpenCallback(int id, rtcOpenCallbackFunc cb) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	ch->onOpen = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetClosedCallback(int id, rtcClosedCallbackFunc cb) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	ch->onClosed = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetErrorCallback(int id, rtcErrorCallbackFunc cb) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	ch->onError = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSetMessageCallback(int id, rtcMessageCallbackFunc cb) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	ch->onMessage = cb;
	if (cb)
		ch->buffering = false;

	// Deliver what arrived before there was somebody to receive it. The callback may delete the channel or clear
	// itself, so the record is looked up again for every message, and what is left goes back to the queue.
	if (cb && !ch->pending.empty()) {
		std::vector<rtc::message_variant> pending = std::move(ch->pending);
		ch->pending.clear();
		for (auto it = pending.begin(); it != pending.end(); ++it) {
			ch = findChannel(id);
			if (!ch)
				break;
			if (!ch->onMessage) {
				ch->pending.insert(ch->pending.begin(), std::make_move_iterator(it),
				                   std::make_move_iterator(pending.end()));
				break;
			}
			deliver(*ch, *it);
		}
	}
	return RTC_ERR_SUCCESS;
}

int rtcSetBufferedAmountLowCallback(int id, rtcBufferedAmountLowCallbackFunc cb) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	ch->onBufferedLow = cb;
	return RTC_ERR_SUCCESS;
}

int rtcSendMessage(int id, const char *data, int size) {
	ChannelRec *ch = findChannel(id);
	if (!ch || ch->closed || (!data && size))
		return RTC_ERR_INVALID;

	bool sent;
	if (size < 0)
		sent = ch->dc->send(rtc::message_variant(std::string(data)));
	else
		sent = ch->dc->send(reinterpret_cast<const rtc::byte *>(data), static_cast<size_t>(size));
	return sent ? RTC_ERR_SUCCESS : RTC_ERR_FAILURE;
}

int rtcClose(int id) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	if (!ch->closed)
		ch->dc->close();
	return RTC_ERR_SUCCESS;
}

bool rtcIsOpen(int id) {
	ChannelRec *ch = findChannel(id);
	return ch && !ch->closed && ch->dc->isOpen();
}

bool rtcIsClosed(int id) {
	ChannelRec *ch = findChannel(id);
	return !ch || ch->closed;
}

int rtcGetBufferedAmount(int id) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	return static_cast<int>(ch->dc->bufferedAmount());
}

int rtcSetBufferedAmountLowThreshold(int id, int amount) {
	ChannelRec *ch = findChannel(id);
	if (!ch || amount < 0)
		return RTC_ERR_INVALID;
	ch->dc->setBufferedAmountLowThreshold(static_cast<size_t>(amount));
	return RTC_ERR_SUCCESS;
}

int rtcMaxMessageSize(int id) {
	ChannelRec *ch = findChannel(id);
	if (!ch)
		return RTC_ERR_INVALID;
	return static_cast<int>(ch->dc->maxMessageSize());
}

int rtcGetDataChannelLabel(int dc, char *buffer, int size) {
	ChannelRec *ch = findChannel(dc);
	if (!ch)
		return RTC_ERR_INVALID;
	return copyString(ch->dc->label(), buffer, size);
}

int rtcGetDataChannelProtocol(int dc, char *buffer, int size) {
	ChannelRec *ch = findChannel(dc);
	if (!ch)
		return RTC_ERR_INVALID;
	return copyString(ch->dc->protocol(), buffer, size);
}

void rtcCleanup(void) {}

} // extern "C"
