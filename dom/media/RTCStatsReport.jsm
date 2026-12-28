/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

"use strict";

this.EXPORTED_SYMBOLS = ["convertToRTCStatsReport"];

const CANDIDATE_TYPES = { host: "host", serverreflexive: "srflx",
                          peerreflexive: "prflx", relayed: "relay" };
const PAIR_STATES = { inprogress: "in-progress", cancelled: "failed" };

/**
 * What C++ counted, in the names and units a page knows from
 * https://w3c.github.io/webrtc-stats/
 *
 * dict      an RTCStatsReportInternal
 * call      what PeerConnection.js knows of the connection (_statsCall there):
 *           { sections: [{ mid, transceiver, transport, ufrag }],
 *             codecs(transceiver, sending), sources: [{ track, kind }],
 *             channels, dtlsState, iceState }; none once it is closed
 * selector  { sender } or { receiver }: only what belongs to it, else null
 */
function convertToRTCStatsReport(dict, call, selector) {
  let report = {};
  let now = dict.timestamp || Date.now();
  let add = (type, id, members, timestamp) => {
    let stat = { id, type, timestamp: timestamp || now };
    for (let name in members) {
      if (members[name] !== undefined) {
        stat[name] = members[name];
      }
    }
    report[id] = stat;
    return id;
  };

  let { sections, codecs, sources, channels, dtlsState, iceState } =
    call || { sections: [], sources: [], channels: [] };

  let transports = new Map();
  let transport = level => {
    let id = "transport_" + level;
    if (!transports.has(level)) {
      transports.set(level, { dtlsState, iceState,
        iceLocalUsernameFragment: (sections[level] || {}).ufrag,
        bytesSent: 0, bytesReceived: 0 });
    }
    return id;
  };
  // (C++ names a stream "... aLevel=N")
  let levelOf = name => +(/aLevel=(\d+)/.exec(name) || [0, 0])[1];

  let videoSource = new Map();
  let ends = new Map(); // which sender or receiver an RTP stream belongs to
  let rtp = (stat, sending) => {
    let { level, mediaType: kind, isRemote } = stat;
    let { mid, transceiver, transport: at = level } = sections[level] || {};
    let own = (sending ? "outbound-rtp_" : "inbound-rtp_") + kind + "_" + level +
      (stat.rid ? "_" + stat.rid : "");
    let common = {
      ssrc: stat.ssrc === undefined ? undefined : +stat.ssrc,
      kind, mediaType: kind, transportId: transport(at)
    };
    if (isRemote) {
      common.localId = own;
      return { id: "remote-" + (sending ? "inbound-rtp_" : "outbound-rtp_") +
                   kind + "_" + level + (stat.rid ? "_" + stat.rid : ""),
               own, common };
    }
    common.mid = mid;
    if (transceiver) {
      ends.set(own, sending ? transceiver.sender : transceiver.receiver);
      let codec = codecs(transceiver, sending)
        .find(c => c.payloadType === stat.payloadType);
      if (codec) {
        common.codecId = add("codec", ["codec", at, codec.payloadType,
                                       sending ? "out" : "in"].join("_"),
                             Object.assign({ transportId: transport(at) }, codec));
      }
    }
    if (kind == "video") {
      Object.assign(common, {
        frameWidth: stat.width || undefined,
        frameHeight: stat.height || undefined,
        framesPerSecond: stat.framesPerSecond,
        nackCount: stat.nackCount, firCount: stat.firCount,
        pliCount: stat.pliCount
      });
    }
    return { id: own, own, common, transceiver };
  };

  let arrived = dict.inboundRTPStreamStats || [];
  let left = dict.outboundRTPStreamStats || [];

  for (let stat of arrived.filter(s => !s.isRemote)) {
    let { id, common, transceiver } = rtp(stat, false);
    add("inbound-rtp", id, Object.assign(common, {
      trackIdentifier: transceiver && transceiver.receiver.track.id,
      packetsReceived: stat.packetsReceived,
      packetsLost: stat.packetsLost,
      packetsDiscarded: stat.discardedPackets,
      jitter: stat.jitter,
      bytesReceived: stat.payloadBytes,
      headerBytesReceived: stat.headerBytes,
      lastPacketReceivedTimestamp: stat.lastPacket,
      framesReceived: stat.frames,
      framesDecoded: stat.framesShown,
      framesDropped: stat.frames === undefined ? undefined
        : Math.max(0, stat.frames - stat.framesShown),
      audioLevel: stat.audioLevel,
      totalAudioEnergy: stat.totalAudioEnergy,
      totalSamplesDuration: stat.totalSamplesDuration,
      mozJitterBufferDelay: stat.mozJitterBufferDelay,
      mozAvSyncDelay: stat.mozAvSyncDelay
    }));
  }
  for (let stat of left.filter(s => !s.isRemote)) {
    let { id, common, transceiver } = rtp(stat, true);
    let track = transceiver && transceiver.sender.track;
    if (track && stat.sourceWidth) {
      videoSource.set(track.id, { width: stat.sourceWidth,
                                  height: stat.sourceHeight,
                                  frames: stat.framesShown,
                                  framesPerSecond: stat.framesPerSecond });
    }
    add("outbound-rtp", id, Object.assign(common, {
      mediaSourceId: track ? "media-source_" + track.id : undefined,
      rid: stat.rid,
      active: stat.active,
      packetsSent: stat.packetsSent,
      bytesSent: stat.payloadBytes,
      headerBytesSent: stat.headerBytes,
      framesEncoded: stat.frames,
      framesSent: stat.frames,
      keyFramesEncoded: stat.keyFrames
    }));
  }

  // What the far end says of the same streams
  for (let stat of left.filter(s => s.isRemote)) {
    let { id, own, common } = rtp(stat, false);
    if (report[own]) {
      add("remote-outbound-rtp", id, Object.assign(common, {
        codecId: report[own].codecId,
        packetsSent: stat.packetsSent,
        bytesSent: stat.bytesSent,
        remoteTimestamp: stat.timestamp
      }), stat.lastReport);
      report[own].remoteId = id;
    }
  }
  for (let stat of arrived.filter(s => s.isRemote)) {
    let { id, own, common } = rtp(stat, true);
    if (report[own]) {
      let kind = common.kind;
      let clock = (report[report[own].codecId] || {}).clockRate;
      add("remote-inbound-rtp", id, Object.assign(common, {
        codecId: report[own].codecId,
        packetsReceived: stat.packetsReceived,
        packetsLost: stat.packetsLost,
        // (of a sound it is said in steps of the codec's clock, by thousands)
        jitter: kind == "video" ? stat.jitter
          : clock && stat.jitter * 1000 / clock,
        roundTripTime: stat.mozRtt > 0 ? stat.mozRtt / 1000 : undefined
      }), stat.lastReport);
      report[own].remoteId = id;
    }
  }

  for (let { track, kind } of sources) {
    add("media-source", "media-source_" + track.id,
        Object.assign({ trackIdentifier: track.id, kind },
                      videoSource.get(track.id)));
  }

  let candidateId = (local, codeword) =>
    (local ? "local" : "remote") + "-candidate_" + codeword;
  for (let stat of dict.iceCandidateStats || []) {
    let local = stat.type == "local-candidate";
    let type = CANDIDATE_TYPES[stat.candidateType];
    let level = levelOf(stat.componentId);
    add(stat.type, candidateId(local, stat.id), {
      transportId: transport(level),
      // (none: one the page was not told of, see T-790)
      address: stat.ipAddress || undefined,
      port: stat.ipAddress ? stat.portNumber : undefined,
      protocol: stat.transport,
      candidateType: type,
      priority: stat.priority,
      foundation: stat.foundation,
      relayProtocol: local && type == "relay" ? stat.mozLocalTransport : undefined,
      usernameFragment: local ? (sections[level] || {}).ufrag : undefined,
      tcpType: stat.tcpType
    });
  }
  for (let stat of dict.iceCandidatePairStats || []) {
    let level = levelOf(stat.componentId);
    let id = add("candidate-pair", "candidate-pair_" + stat.id, {
      transportId: transport(level),
      localCandidateId: candidateId(true, stat.localCandidateId),
      remoteCandidateId: candidateId(false, stat.remoteCandidateId),
      state: PAIR_STATES[stat.state] || stat.state,
      nominated: stat.nominated,
      selected: stat.selected,
      priority: stat.priority,
      bytesSent: stat.bytesSent,
      bytesReceived: stat.bytesReceived,
      currentRoundTripTime: stat.rtt === undefined ? undefined : stat.rtt / 1000,
      totalRoundTripTime: stat.totalRtt / 1000,
      responsesReceived: stat.responses
    });
    if (stat.selected) {
      Object.assign(transports.get(level), { selectedCandidatePairId: id,
        bytesSent: stat.bytesSent, bytesReceived: stat.bytesReceived });
    }
  }
  for (let [level, members] of transports) {
    add("transport", "transport_" + level, members);
  }

  channels.forEach((channel, n) => {
    add("data-channel", "data-channel_" + n, {
      label: channel.label,
      protocol: channel.protocol,
      dataChannelIdentifier: channel.id === null ? undefined : channel.id,
      state: channel.readyState,
      messagesSent: channel.messagesSent,
      bytesSent: channel.bytesSent,
      messagesReceived: channel.messagesReceived,
      bytesReceived: channel.bytesReceived
    });
  });
  // The connection itself
  let opened = channels.filter(c => c.wasOpen);
  add("peer-connection", "peer-connection", {
    dataChannelsOpened: opened.length,
    dataChannelsClosed: opened.filter(c => c.readyState != "open").length
  });

  // Every "...Id" names another part of the report, or is not there.
  let references = stat => Object.keys(stat).filter(name => /Id$/.test(name));
  for (let id in report) {
    for (let name of references(report[id])) {
      if (!report[report[id][name]]) {
        delete report[id][name];
      }
    }
  }

  if (!selector) {
    return report;
  }
  let wanted = {};
  let take = id => {
    if (!wanted[id]) {
      wanted[id] = report[id];
      references(report[id]).forEach(name => take(report[id][name]));
    }
  };
  for (let [id, end] of ends) {
    if (end == (selector.sender || selector.receiver)) {
      take(id);
    }
  }
  return wanted;
}

this.convertToRTCStatsReport = convertToRTCStatsReport;
