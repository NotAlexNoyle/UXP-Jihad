/* jshint moz:true, browser:true */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

"use strict";

const {classes: Cc, interfaces: Ci, utils: Cu, results: Cr} = Components;

Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/XPCOMUtils.jsm");
XPCOMUtils.defineLazyModuleGetter(this, "PeerConnectionIdp",
  "resource://gre/modules/media/PeerConnectionIdp.jsm");
XPCOMUtils.defineLazyModuleGetter(this, "convertToRTCStatsReport",
  "resource://gre/modules/media/RTCStatsReport.jsm");

const PC_CONTRACT = "@mozilla.org/dom/peerconnection;1";
const PC_OBS_CONTRACT = "@mozilla.org/dom/peerconnectionobserver;1";
const PC_ICE_CONTRACT = "@mozilla.org/dom/rtcicecandidate;1";
const PC_SESSION_CONTRACT = "@mozilla.org/dom/rtcsessiondescription;1";
const PC_MANAGER_CONTRACT = "@mozilla.org/dom/peerconnectionmanager;1";
const PC_STATS_CONTRACT = "@mozilla.org/dom/rtcstatsreport;1";
const PC_STATIC_CONTRACT = "@mozilla.org/dom/peerconnectionstatic;1";
const PC_SENDER_CONTRACT = "@mozilla.org/dom/rtpsender;1";
const PC_RECEIVER_CONTRACT = "@mozilla.org/dom/rtpreceiver;1";
const PC_TRANSCEIVER_CONTRACT = "@mozilla.org/dom/rtptransceiver;1";
const PC_COREQUEST_CONTRACT = "@mozilla.org/dom/createofferrequest;1";
const PC_DTMF_SENDER_CONTRACT = "@mozilla.org/dom/rtcdtmfsender;1";

// (webrtc.org's kMaxSimulcastStreams)
const MAX_ENCODINGS = 4;
let gTransactions = 0;

const PC_CID = Components.ID("{bdc2e533-b308-4708-ac8e-a8bfade6d851}");
const PC_OBS_CID = Components.ID("{d1748d4c-7f6a-4dc5-add6-d55b7678537e}");
const PC_ICE_CID = Components.ID("{02b9970c-433d-4cc2-923d-f7028ac66073}");
const PC_SESSION_CID = Components.ID("{1775081b-b62d-4954-8ffe-a067bbf508a7}");
const PC_MANAGER_CID = Components.ID("{7293e901-2be3-4c02-b4bd-cbef6fc24f78}");
const PC_STATS_CID = Components.ID("{7fe6e18b-0da3-4056-bf3b-440ef3809e06}");
const PC_STATIC_CID = Components.ID("{0fb47c47-a205-4583-a9fc-cbadf8c95880}");
const PC_SENDER_CID = Components.ID("{4fff5d46-d827-4cd4-a970-8fd53977440e}");
const PC_RECEIVER_CID = Components.ID("{d974b814-8fde-411c-8c45-b86791b81030}");
const PC_TRANSCEIVER_CID = Components.ID("{09475754-103a-41f5-a2d0-e1f27eb0b537}");
const PC_COREQUEST_CID = Components.ID("{74b2122d-65a8-4824-aa9e-3d664cb75dc2}");
const PC_DTMF_SENDER_CID = Components.ID("{3610C242-654E-11E6-8EC0-6D1BE389A607}");

function logMsg(msg, file, line, flag, winID) {
  let scriptErrorClass = Cc["@mozilla.org/scripterror;1"];
  let scriptError = scriptErrorClass.createInstance(Ci.nsIScriptError);
  scriptError.initWithWindowID(msg, file, null, line, 0, flag,
                               "content javascript", winID);
  let console = Cc["@mozilla.org/consoleservice;1"].
  getService(Ci.nsIConsoleService);
  console.logMessage(scriptError);
}

let setupPrototype = (_class, dict) => {
  _class.prototype.classDescription = _class.name;
  Object.assign(_class.prototype, dict);
};

// Global list of PeerConnection objects, so they can be cleaned up when
// a page is torn down. (Maps inner window ID to an array of PC objects).
class GlobalPCList {
  constructor() {
    this._list = {};
    this._networkdown = false; // XXX Need to query current state somehow
    this._lifecycleobservers = {};
    this._nextId = 1;
    Services.obs.addObserver(this, "inner-window-destroyed", true);
    Services.obs.addObserver(this, "profile-change-net-teardown", true);
    Services.obs.addObserver(this, "network:offline-about-to-go-offline", true);
    Services.obs.addObserver(this, "network:offline-status-changed", true);
    Services.obs.addObserver(this, "gmp-plugin-crash", true);
    Services.obs.addObserver(this, "PeerConnection:response:allow", true);
    Services.obs.addObserver(this, "PeerConnection:response:deny", true);
    if (Cc["@mozilla.org/childprocessmessagemanager;1"]) {
      let mm = Cc["@mozilla.org/childprocessmessagemanager;1"].getService(Ci.nsIMessageListenerManager);
      mm.addMessageListener("gmp-plugin-crash", this);
    }
  }

  notifyLifecycleObservers(pc, type) {
    for (var key of Object.keys(this._lifecycleobservers)) {
      this._lifecycleobservers[key](pc, pc._winID, type);
    }
  }

  addPC(pc) {
    let winID = pc._winID;
    if (this._list[winID]) {
      this._list[winID].push(Cu.getWeakReference(pc));
    } else {
      this._list[winID] = [Cu.getWeakReference(pc)];
    }
    pc._globalPCListId = this._nextId++;
    this.removeNullRefs(winID);
  }

  findPC(globalPCListId) {
    for (let winId in this._list) {
      if (this._list.hasOwnProperty(winId)) {
        for (let pcref of this._list[winId]) {
          let pc = pcref.get();
          if (pc && pc._globalPCListId == globalPCListId) {
            return pc;
          }
        }
      }
    }
    return null;
  }

  // A page left in the middle of a call: its streams, which nobody hears any
  // more, keep the media clock and the sound device going until the collectors
  // come by, half a minute later on a quiet device. So they are asked to.
  _sweepSoon() {
    this._sweep = Cc["@mozilla.org/timer;1"].createInstance(Ci.nsITimer);
    this._sweep.initWithCallback(() => {
      this._sweep = null;
      Cu.schedulePreciseGC(() => Cu.forceCC());
    }, 1500, Ci.nsITimer.TYPE_ONE_SHOT);
  }

  removeNullRefs(winID) {
    if (this._list[winID] === undefined) {
      return;
    }
    this._list[winID] = this._list[winID].filter(
      function(e, i, a) { return e.get() !== null; });

    if (this._list[winID].length === 0) {
      delete this._list[winID];
    }
  }

  hasActivePeerConnection(winID) {
    this.removeNullRefs(winID);
    return !!this._list[winID];
  }

  handleGMPCrash(data) {
    let broadcastPluginCrash = function(list, winID, pluginID, pluginName) {
      if (list.hasOwnProperty(winID)) {
        list[winID].forEach(function(pcref) {
          let pc = pcref.get();
          if (pc) {
            pc._pc.pluginCrash(pluginID, pluginName);
          }
        });
      }
    };

    // a plugin crashed; if it's associated with any of our PCs, fire an
    // event to the DOM window
    for (let winId in this._list) {
      broadcastPluginCrash(this._list, winId, data.pluginID, data.pluginName);
    }
  }

  receiveMessage({ name, data }) {
    if (name == "gmp-plugin-crash") {
      this.handleGMPCrash(data);
    }
  }

  observe(subject, topic, data) {
    let cleanupPcRef = function(pcref) {
      let pc = pcref.get();
      if (pc) {
        pc._suppressEvents = true;
        pc.close();
      }
    };

    let cleanupWinId = function(list, winID) {
      if (list.hasOwnProperty(winID)) {
        list[winID].forEach(cleanupPcRef);
        delete list[winID];
      }
    };

    if (topic == "inner-window-destroyed") {
      let winID = subject.QueryInterface(Ci.nsISupportsPRUint64).data;
      if (this.hasActivePeerConnection(winID)) {
        this._sweepSoon();
      }
      cleanupWinId(this._list, winID);

      if (this._lifecycleobservers.hasOwnProperty(winID)) {
        delete this._lifecycleobservers[winID];
      }
    } else if (topic == "profile-change-net-teardown" ||
               topic == "network:offline-about-to-go-offline") {
      // As Necko doesn't prevent us from accessing the network we still need to
      // monitor the network offline/online state here. See bug 1326483
      this._networkdown = true;
    } else if (topic == "network:offline-status-changed") {
      if (data == "offline") {
        this._networkdown = true;
      } else if (data == "online") {
        this._networkdown = false;
      }
    } else if (topic == "gmp-plugin-crash") {
      if (subject instanceof Ci.nsIWritablePropertyBag2) {
        let pluginID = subject.getPropertyAsUint32("pluginID");
        let pluginName = subject.getPropertyAsAString("pluginName");
        let data = { pluginID, pluginName };
        this.handleGMPCrash(data);
      }
    } else if (topic == "PeerConnection:response:allow" ||
               topic == "PeerConnection:response:deny") {
      var pc = this.findPC(data);
      if (pc) {
        if (topic == "PeerConnection:response:allow") {
          pc._settlePermission.allow();
        } else {
          let err = new pc._win.DOMException("The request is not allowed by " +
              "the user agent or the platform in the current context.",
              "NotAllowedError");
          pc._settlePermission.deny(err);
        }
      }
    }
  }

  _registerPeerConnectionLifecycleCallback(winID, cb) {
    this._lifecycleobservers[winID] = cb;
  }
}
setupPrototype(GlobalPCList, {
  QueryInterface: XPCOMUtils.generateQI([Ci.nsIObserver,
                                         Ci.nsIMessageListener,
                                         Ci.nsISupportsWeakReference,
                                         Ci.IPeerConnectionManager]),
  classID: PC_MANAGER_CID,
  _xpcom_factory: {
    createInstance(outer, iid) {
      if (outer) {
        throw Cr.NS_ERROR_NO_AGGREGATION;
      }
      return _globalPCList.QueryInterface(iid);
    }
  }
});

var _globalPCList = new GlobalPCList();

class RTCIceCandidate {
  init(win) {
    this._win = win;
  }

  __init(dict) {
    if (dict.sdpMid === null && dict.sdpMLineIndex === null) {
      throw new this._win.TypeError(
          "Either sdpMid or sdpMLineIndex must be specified");
    }
    Object.assign(this, { foundation: null, component: null, priority: null,
                          address: null, protocol: null, port: null,
                          type: null, tcpType: null, relatedAddress: null,
                          relatedPort: null }, dict);
    // RFC 8839 5.1 and RFC 6544 4.5: the line's parts, in their order. One
    // that does not keep to them says nothing here.
    let m = new RegExp("^candidate:([A-Za-z0-9+/]{1,32}) ([0-9]{1,3}) (udp|tcp) " +
                       "([0-9]{1,10}) (\\S+) ([0-9]{1,5}) " +
                       "typ (host|srflx|prflx|relay)" +
                       "(?: raddr (\\S+) rport ([0-9]{1,5}))?" +
                       "(?: tcptype (active|passive|so))?(?: \\S+ \\S+)*$", "i")
            .exec(dict.candidate);
    if (!m) {
      return;
    }
    let [, foundation, component, protocol, priority, address, port, type,
         relatedAddress, relatedPort, tcpType] = m;
    [protocol, type] = [protocol.toLowerCase(), type.toLowerCase()];
    if (component < 1 || component > 256 || priority < 1 ||
        priority > 0x7FFFFFFF || port > 65535 || relatedPort > 65535 ||
        (type != "host" && !relatedAddress) ||
        (protocol == "tcp" && type != "relay" && !tcpType)) {
      return;
    }
    Object.assign(this, {
      foundation,
      component: { 1: "rtp", 2: "rtcp" }[component] || null,
      protocol,
      priority: Number(priority),
      address,
      port: Number(port),
      type,
      relatedAddress: relatedAddress || null,
      relatedPort: relatedPort ? Number(relatedPort) : null,
      tcpType: protocol == "tcp" && tcpType ? tcpType.toLowerCase() : null
    });
  }

  toJSON() {
    let { candidate, sdpMid, sdpMLineIndex, usernameFragment } = this;
    return Cu.cloneInto({ candidate, sdpMid, sdpMLineIndex, usernameFragment },
                        this._win);
  }
}
setupPrototype(RTCIceCandidate, {
  classID: PC_ICE_CID,
  contractID: PC_ICE_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports,
                                         Ci.nsIDOMGlobalPropertyInitializer])
});

class RTCSessionDescription {
  init(win) {
    this._win = win;
    this._winID = this._win.QueryInterface(Ci.nsIInterfaceRequestor)
    .getInterface(Ci.nsIDOMWindowUtils).currentInnerWindowID;
  }

  __init({ type, sdp }) {
    Object.assign(this, { _type: type, _sdp: sdp });
  }

  get type() { return this._type; }
  set type(type) {
    this.warn();
    this._type = type;
  }

  get sdp() { return this._sdp; }
  set sdp(sdp) {
    this.warn();
    this._sdp = sdp;
  }

  warn() {
    if (!this._warned) {
      // Warn once per RTCSessionDescription about deprecated writable usage.
      this.logWarning("RTCSessionDescription's members are readonly! " +
                      "Writing to them is deprecated and will break soon!");
      this._warned = true;
    }
  }

  logWarning(msg) {
    let err = this._win.Error();
    logMsg(msg, err.fileName, err.lineNumber, Ci.nsIScriptError.warningFlag,
           this._winID);
  }
}
setupPrototype(RTCSessionDescription, {
  classID: PC_SESSION_CID,
  contractID: PC_SESSION_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports,
                                         Ci.nsIDOMGlobalPropertyInitializer])
});

class RTCStatsReport {
  constructor(win, dict, call, selector) {
    this._win = win;
    this._pcid = dict.pcid;
    this._report = convertToRTCStatsReport(dict, call, selector);
  }

  setInternal(aKey, aObj) {
    return this.__DOM_IMPL__.__set(aKey, aObj);
  }

  // TODO: Remove legacy API eventually
  // see Bug 1328194
  //
  // Since maplike is recent, we still also make the stats available as legacy
  // enumerable read-only properties directly on our content-facing object.
  // Must be called after our webidl sandwich is made.

  makeStatsPublic(warnNullable, isLegacy) {
    let legacyProps = {};
    for (let key in this._report) {
      let internal = Cu.cloneInto(this._report[key], this._win);
      if (isLegacy) {
        internal.type = this._specToLegacyFieldMapping[internal.type] || internal.type;
      }
      this.setInternal(key, internal);
      let value = null; // (made when it is asked for: hardly a page does)
      legacyProps[key] = {
        enumerable: true, configurable: false,
        get: Cu.exportFunction(function() {
          if (warnNullable.warn) {
            warnNullable.warn();
            warnNullable.warn = null;
          }
          if (!value) {
            value = Cu.cloneInto(this._report[key], this._win);
            value.type = this._specToLegacyFieldMapping[value.type] || value.type;
          }
          return value;
        }.bind(this), this.__DOM_IMPL__.wrappedJSObject)
      };
    }
    Object.defineProperties(this.__DOM_IMPL__.wrappedJSObject, legacyProps);
  }

  get mozPcid() { return this._pcid; }

  __onget(key, value) {
    /* Do whatever here */
  }
}
setupPrototype(RTCStatsReport, {
  classID: PC_STATS_CID,
  contractID: PC_STATS_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports]),
  _specToLegacyFieldMapping: {
        "inbound-rtp": "inboundrtp",
        "outbound-rtp": "outboundrtp",
        "candidate-pair": "candidatepair",
        "local-candidate": "localcandidate",
        "remote-candidate": "remotecandidate"
  }
});

class RTCPeerConnection {
  constructor() {
    this._receiveStreams = new Map();
    // Used to fire onaddstream, remove when we don't do that anymore.
    this._newStreams = [];
    this._transceivers = [];
    this._gone = new WeakSet(); // of these the ones an answer closed
    this._takenBack = [];
    this._channels = [];

    this._pc = null;
    this._closed = false;

    // What waits for its turn, the running one first
    this._operations = [];
    this._updateNegotiationNeededOnEmptyChain = false;
    this._statsChain = Promise.resolve();

    // Whether the current descriptions were made by an offer of ours
    this._weOffered = false;
    this._descriptions = {};
    // http://rtcweb-wg.github.io/jsep/#rfc.section.4.1.9
    // canTrickle == null means unknown; when a remote description is received it
    // is set to true or false based on the presence of the "trickle" ice-option
    this._canTrickle = null;

    // States
    this._iceGatheringState = this._iceConnectionState = "new";
    this._connectionState = "new";

    // restartIce(): the credentials an offer is to replace
    this._ufragsToReplace = [];
    // The same for new servers or another policy, which ask for no offer
    this._ufragsToRenew = [];

    this._hasStunServer = this._hasTurnServer = false;
    this._iceGatheredRelayCandidates = false;

  // TODO: Remove legacy API eventually
  // see Bug 1328194
  this._onGetStatsIsLegacy = false;
  }

  init(win) {
    this._win = win;
  }

  __init(rtcConfig) {
    this._winID = this._win.QueryInterface(Ci.nsIInterfaceRequestor)
    .getInterface(Ci.nsIDOMWindowUtils).currentInnerWindowID;
    this._config = this._readConfiguration(rtcConfig,
        "RTCPeerConnection constructor passed invalid RTCConfiguration");
    if (this._config.certificates.some(c => c.expires <= Date.now())) {
      throw new this._win.DOMException(
          "Unable to create RTCPeerConnection with an expired certificate",
          "InvalidAccessError");
    }
    var principal = Cu.getWebIDLCallerPrincipal();
    this._isChrome = Services.scriptSecurityManager.isSystemPrincipal(principal);

    if (_globalPCList._networkdown) {
      throw new this._win.DOMException(
          "Can't create RTCPeerConnections when the network is down",
          "InvalidStateError");
    }

    this.makeGetterSetterEH("ontrack");
    this.makeLegacyGetterSetterEH("onaddstream", "Use peerConnection.ontrack instead.");
    this.makeLegacyGetterSetterEH("onaddtrack", "Use peerConnection.ontrack instead.");
    this.makeGetterSetterEH("onicecandidate");
    this.makeGetterSetterEH("onnegotiationneeded");
    this.makeGetterSetterEH("onsignalingstatechange");
    this.makeGetterSetterEH("onremovestream");
    this.makeGetterSetterEH("ondatachannel");
    this.makeGetterSetterEH("oniceconnectionstatechange");
    this.makeGetterSetterEH("onicegatheringstatechange");
    this.makeGetterSetterEH("onconnectionstatechange");
    this.makeGetterSetterEH("onidentityresult");
    this.makeGetterSetterEH("onpeeridentity");
    this.makeGetterSetterEH("onidpassertionerror");
    this.makeGetterSetterEH("onidpvalidationerror");

    this._pc = new this._win.PeerConnectionImpl();
    this.__DOM_IMPL__._innerObject = this;
    this._observer = new this._win.PeerConnectionObserver(this.__DOM_IMPL__);

    // Warn just once per PeerConnection about deprecated getStats usage.
    this._warnDeprecatedStatsAccessNullable = { warn: () =>
      this.logWarning("non-maplike pc.getStats access is deprecated, and will be removed in the near future! " +
                      "See http://w3c.github.io/webrtc-pc/#getstats-example for usage.") };

    this._warnDeprecatedStatsCallbacksNullable = { warn: () =>
      this.logWarning("Callback-based pc.getStats is deprecated, and will be removed in the near future! Use promise-version! " +
                      "See http://w3c.github.io/webrtc-pc/#getstats-example for usage.") };

    // Add a reference to the PeerConnection to global list (before init).
    _globalPCList.addPC(this);

    this._impl.initialize(this._observer, this._win,
                          this._configurationInUse(this._config),
                          Services.tm.currentThread);

    this._certificateReady = this._initCertificate(this._config.certificates[0]);
    this._initIdp();
    _globalPCList.notifyLifecycleObservers(this, "initialized");
  }

  get _impl() {
    if (!this._pc) {
      throw new this._win.DOMException(
          "RTCPeerConnection is gone (did you enter Offline mode?)",
          "InvalidStateError");
    }
    return this._pc;
  }

  getConfiguration() {
    // (the page may do with it what it likes)
    return Object.assign({}, this._config, {
      iceServers: this._config.iceServers.map(
        server => Object.assign({}, server, { urls: [...server.urls] })),
      certificates: [...this._config.certificates]
    });
  }

  // https://w3c.github.io/webrtc-pc/#dom-rtcpeerconnection-setconfiguration
  setConfiguration(rtcConfig) {
    this._checkClosed();
    let old = this._config;
    let config = this._readConfiguration(rtcConfig,
        "setConfiguration passed invalid RTCConfiguration");
    let refuse = name => {
      throw new this._win.DOMException(name + " cannot be changed any more",
                                       "InvalidModificationError");
    };
    if (rtcConfig.peerIdentity && config.peerIdentity != old.peerIdentity) {
      refuse("peerIdentity");
    }
    if (rtcConfig.certificates &&
        (config.certificates.length != old.certificates.length ||
         config.certificates.some((c, i) => c != old.certificates[i]))) {
      refuse("certificates");
    }
    if (config.bundlePolicy != old.bundlePolicy) {
      refuse("bundlePolicy");
    }
    if (config.iceCandidatePoolSize != old.iceCandidatePoolSize &&
        this.localDescription) {
      refuse("iceCandidatePoolSize");
    }
    [config.peerIdentity, config.certificates] =
      [old.peerIdentity, old.certificates];

    this._impl.setConfiguration(this._configurationInUse(config));
    this._config = config;
    // JSEP 4.1.18: what is gathered already stays; the next offer gathers anew
    let gathersBy = c => JSON.stringify([c.iceServers, c.iceTransportPolicy]);
    if (gathersBy(config) != gathersBy(old)) {
      this._ufragsToRenew = this._localUfrags();
    }
  }

  // Of several certificates the first is used, as the specification leaves it
  // to the browser.
  async _initCertificate(certificate) {
    if (!certificate) {
      certificate = await this._win.RTCPeerConnection.generateCertificate({
        name: "ECDSA", namedCurve: "P-256"
      });
    }
    this._impl.certificate = certificate;
  }

  _resetPeerIdentityPromise() {
    this._peerIdentity = new this._win.Promise((resolve, reject) => {
      this._resolvePeerIdentity = resolve;
      this._rejectPeerIdentity = reject;
    });
  }

  _initIdp() {
    this._resetPeerIdentityPromise();
    this._lastIdentityValidation = this._win.Promise.resolve();

    let prefName = "media.peerconnection.identity.timeout";
    let idpTimeout = Services.prefs.getIntPref(prefName);
    this._localIdp = new PeerConnectionIdp(this._win, idpTimeout);
    this._remoteIdp = new PeerConnectionIdp(this._win, idpTimeout);
  }

  // https://w3c.github.io/webrtc-pc/#dfn-chain (as later Mozilla has it):
  // an async function that runs now if nothing waits before it.
  _chain(operation) {
    let resolveP, rejectP;
    const p = new Promise((r, e) => {
      resolveP = r;
      rejectP = e;
    });
    this._operations.push(() => {
      operation().then(resolveP, rejectP);
      const doNextOperation = () => {
        // Spec behavior is to NOT settle outstanding promises on close.
        if (this._closed) {
          return;
        }
        this._operations.shift();
        if (this._operations.length) {
          this._operations[0]();
        } else if (this._updateNegotiationNeededOnEmptyChain) {
          this._updateNegotiationNeededOnEmptyChain = false;
          this.updateNegotiationNeeded();
        }
      };
      p.then(doNextOperation, doNextOperation);
    });
    if (this._operations.length == 1) {
      this._operations[0]();
    }
    return p;
  }

  // It's basically impossible to use async directly in JSImplemented code,
  // because the implicit promise must be wrapped to the right type for content.
  //
  // The _async wrapper takes care of this. The _legacy wrapper implements
  // legacy callbacks in a manner that produces correct line-numbers in errors,
  // provided that methods validate their inputs before putting themselves on
  // the pc's operations chain.
  //
  // These wrappers also serve as guards against settling promises past close().

  _async(func) {
    return this._win.Promise.resolve(this._closeWrapper(func));
  }

  _legacy(...args) {
    return this._win.Promise.resolve(this._legacyCloseWrapper(...args));
  }

  _auto(onSucc, onErr, func) {
    return (typeof onSucc == "function") ? this._legacy(onSucc, onErr, func)
                                         : this._async(func);
  }

  async _closeWrapper(func) {
    let closed = this._closed;
    try {
      let result = await func();
      if (!closed && this._closed) {
        await new Promise(() => {});
      }
      return result;
    } catch (e) {
      if (!closed && this._closed) {
        await new Promise(() => {});
      }
      throw e;
    }
  }

  async _legacyCloseWrapper(onSucc, onErr, func) {

    let wrapCallback = cb => result => {
      try {
        cb && cb(result);
      } catch (e) {
        this.logErrorAndCallOnError(e);
      }
    };

    try {
      wrapCallback(onSucc)(await func());
    } catch (e) {
      wrapCallback(onErr)(e);
    }
  }

  // This implements the fairly common "Queue a task" logic
  async _queueTaskWithClosedCheck(func) {
    return new this._win.Promise(resolve => {
      Services.tm.mainThread.dispatch({ run: () => {
        if (!this._closed) {
          func();
          resolve();
        }
      }}, Ci.nsIThread.DISPATCH_NORMAL);
    });
  }

  /**
   * An RTCConfiguration may look like this:
   *
   * { "iceServers": [ { urls: "stun:stun.example.org", },
   *                   { url: "stun:stun.example.org", }, // deprecated version
   *                   { urls: ["turn:turn1.x.org", "turn:turn2.x.org"],
   *                     username:"jib", credential:"mypass"} ] }
   *
   * This checks it and answers one of our own with everything in it, as the
   * page may ask for it back.
   *   msg - Error message to detail which array-entry failed, if any.
   */
  _readConfiguration({ iceServers = [], iceTransportPolicy, bundlePolicy,
                       iceCandidatePoolSize, peerIdentity,
                       certificates = [] }, msg) {
    return {
      iceServers: iceServers.map(server => this._readIceServer(server, msg)),
      iceTransportPolicy,
      bundlePolicy,
      rtcpMuxPolicy: "require",
      iceCandidatePoolSize,
      peerIdentity,
      certificates: [...certificates]
    };
  }

  _readIceServer({ urls, url, username, credential, credentialType }, msg) {
    if (urls === undefined && url !== undefined) {
      // TODO: Remove support for legacy iceServer.url eventually (Bug 1116766)
      urls = url;
      this.logWarning("RTCIceServer.url is deprecated! Use urls instead.");
    }
    if (urls === undefined) {
      throw new this._win.TypeError(msg + " - missing urls");
    }
    let refuse = (why, name) => {
      throw new this._win.DOMException(msg + " - " + why, name);
    };
    urls = typeof urls == "string" ? [urls] : [...urls];
    if (!urls.length) {
      refuse("empty urls", "SyntaxError");
    }
    for (let text of urls) {
      // RFC 7064 and 7065. Theirs are no URLs with "//", a path or a user.
      let m = new RegExp("^(stuns?|turns?):" +
                         "(?:\\[[0-9a-f:.]+\\]|[^\\s:/?#@\\\\\\[\\]]+)" +
                         "(?::([0-9]{1,5}))?(\\?transport=(?:udp|tcp))?$", "i")
              .exec(text);
      let isTurn = m && m[1].toLowerCase().startsWith("turn");
      if (!m || m[2] > 65535 || (m[3] && !isTurn)) {
        refuse("malformed URI: " + text, "SyntaxError");
      }
      if (isTurn) {
        if (username === undefined) {
          refuse("missing username: " + text, "InvalidAccessError");
        }
        // RFC 8489 14.3
        if (this._byteLength(username) > 509) {
          refuse("username longer than 509 bytes: " + username,
                 "InvalidAccessError");
        }
        if (!credential) {
          refuse("missing credential: " + text, "InvalidAccessError");
        }
      }
      if (m[1].toLowerCase() == "stuns") {
        this.logWarning("STUNS is not yet supported.");
      }
    }
    if (credentialType != "password") {
      this.logWarning("RTCConfiguration TURN credentialType \"" +
                      credentialType +
                      "\" is not yet implemented. Treating as password." +
                      " https://bugzil.la/1247616");
    }
    let server = { urls };
    if (username !== undefined) {
      server.username = username;
    }
    if (credential !== undefined) {
      Object.assign(server, { credential, credentialType });
    }
    return server;
  }

  // What the C++ side is to work by: the page's configuration and our settings
  _configurationInUse(config) {
    config = Object.assign({}, config);
    if (Services.prefs.getBoolPref("media.peerconnection.ice.relay_only")) {
      config.iceTransportPolicy = "relay";
    }
    if (!config.iceServers.length ||
        !Services.prefs.getBoolPref("media.peerconnection.use_document_iceservers")) {
      let msg = "Ignoring invalid media.peerconnection.default_iceservers in about:config";
      try {
        config.iceServers = JSON.parse(
            Services.prefs.getCharPref("media.peerconnection.default_iceservers") || "[]")
          .map(server => this._readIceServer(
            Object.assign({ credentialType: "password" }, server), msg));
      } catch (e) {
        this.logWarning(msg);
        config.iceServers = [];
      }
    }
    let all = [].concat(...config.iceServers.map(server => server.urls));
    this._hasTurnServer = all.some(url => /^turn/i.test(url));
    this._hasStunServer = all.some(url => /^stun/i.test(url));
    if (all.length >= 5) {
      this.logWarning("Using five or more STUN/TURN servers causes problems");
    } else if (all.length > 2) {
      this.logWarning("Using more than two STUN/TURN servers slows down discovery");
    }
    return config;
  }

  _byteLength(text) {
    return text.length * 3 < 65536 && /^[\u0000-\u007f]*$/.test(text)
      ? text.length : unescape(encodeURIComponent(text)).length;
  }

  // Ideally, this should be of the form _checkState(state),
  // where the state is taken from an enumeration containing
  // the valid peer connection states defined in the WebRTC
  // spec. See Bug 831756.
  _checkClosed() {
    if (this._closed) {
      throw new this._win.DOMException("Peer connection is closed",
                                       "InvalidStateError");
    }
  }

  dispatchEvent(event) {
    // PC can close while events are firing if there is an async dispatch
    // in c++ land. But let through "closed" signaling and ice connection events.
    if (!this._suppressEvents) {
      this.__DOM_IMPL__.dispatchEvent(event);
    }
  }

  // Log error message to web console and window.onerror, if present.
  logErrorAndCallOnError(e) {
    this.logMsg(e.message, e.fileName, e.lineNumber, Ci.nsIScriptError.exceptionFlag);

    // Safely call onerror directly if present (necessary for testing)
    try {
      if (typeof this._win.onerror === "function") {
        this._win.onerror(e.message, e.fileName, e.lineNumber);
      }
    } catch (e) {
      // If onerror itself throws, service it.
      try {
        this.logMsg(e.message, e.fileName, e.lineNumber, Ci.nsIScriptError.errorFlag);
      } catch (e) {}
    }
  }

  logError(msg) {
    this.logStackMsg(msg, Ci.nsIScriptError.errorFlag);
  }

  logWarning(msg) {
    this.logStackMsg(msg, Ci.nsIScriptError.warningFlag);
  }

  logStackMsg(msg, flag) {
    let err = this._win.Error();
    this.logMsg(msg, err.fileName, err.lineNumber, flag);
  }

  logMsg(msg, file, line, flag) {
    return logMsg(msg, file, line, flag, this._winID);
  }

  getEH(type) {
    return this.__DOM_IMPL__.getEventHandler(type);
  }

  setEH(type, handler) {
    this.__DOM_IMPL__.setEventHandler(type, handler);
  }

  makeGetterSetterEH(name) {
    Object.defineProperty(this, name,
                          {
                            get() { return this.getEH(name); },
                            set(h) { return this.setEH(name, h); }
                          });
  }

  makeLegacyGetterSetterEH(name, msg) {
    Object.defineProperty(this, name,
                          {
                            get() { return this.getEH(name); },
                            set(h) {
                              this.logWarning(name + " is deprecated! " + msg);
                              return this.setEH(name, h);
                            }
                          });
  }

  createOffer(optionsOrOnSucc, onErr, options) {
    let onSuccess = null;
    if (typeof optionsOrOnSucc == "function") {
      onSuccess = optionsOrOnSucc;
    } else {
      options = optionsOrOnSucc;
    }

    // This entry-point handles both new and legacy call sig. Decipher which one
    if (onSuccess) {
      return this._legacy(onSuccess, onErr, () => this._createOffer(options));
    }

    return this._async(() => this._createOffer(options));
  }

  // Ensures that we have at least one transceiver of |kind| that is
  // configured to receive. It will create one if necessary.
  _ensureOfferToReceive(kind) {
    let hasRecv = this._transceivers.some(
      transceiver =>
        transceiver.getKind() == kind &&
        (transceiver.direction == "sendrecv" || transceiver.direction == "recvonly") &&
        !transceiver.stopped);

    if (!hasRecv) {
      this._addTransceiverNoEvents(kind, {direction: "recvonly"});
    }
  }

  // Handles offerToReceiveAudio/Video
  _ensureTransceiversForOfferToReceive({ offerToReceiveAudio,
                                         offerToReceiveVideo }) {
    for (let [kind, wanted] of [["audio", offerToReceiveAudio],
                                ["video", offerToReceiveVideo]]) {
      if (wanted) {
        this._ensureOfferToReceive(kind);
      } else if (wanted === false) {
        this._transceivers
          .filter(t => t.getKind() == kind && !t.stopped)
          .forEach(t => {
            if (t.direction == "sendrecv") {
              t.setDirectionInternal("sendonly");
            } else if (t.direction == "recvonly") {
              t.setDirectionInternal("inactive");
            }
          });
      }
    }
    this._syncTransceivers();
  }

  _checkState(what, ...states) {
    if (!states.includes(this.signalingState)) {
      throw new this._win.DOMException(
          "Cannot " + what + " in " + this.signalingState, "InvalidStateError");
    }
  }

  _createOffer(options) {
    this._checkClosed();
    let origin = Cu.getWebIDLCallerPrincipal().origin;
    this._ensureTransceiversForOfferToReceive(options);
    return this._chain(async () => Cu.cloneInto(
      { type: "offer", sdp: await this._offerSdp(options, origin) }, this._win));
  }

  // (within the chain)
  async _offerSdp(options, origin) {
    this._checkState("create an offer", "stable", "have-local-offer");
    let haveAssertion;
    if (this._localIdp.enabled) {
      haveAssertion = this._getIdentityAssertion(origin);
    }
    await this._getPermission();
    await this._certificateReady;
    let restart = this._ufragsToReplace.length || this._ufragsToRenew.length;
    let sdp = await new Promise((resolve, reject) => {
      this._onCreateOfferSuccess = resolve;
      this._onCreateOfferFailure = reject;
      this._impl.createOffer(restart
        ? Object.assign({}, options, { iceRestart: true }) : options);
    });
    if (haveAssertion) {
      await haveAssertion;
      sdp = this._localIdp.addIdentityAttribute(sdp);
    }
    return sdp;
  }

  createAnswer(optionsOrOnSucc, onErr) {
    // This entry-point handles both new and legacy call sig. Decipher which one
    if (typeof optionsOrOnSucc == "function") {
      return this._legacy(optionsOrOnSucc, onErr, () => this._createAnswer({}));
    }
    return this._async(() => this._createAnswer(optionsOrOnSucc));
  }

  _createAnswer(options) {
    this._checkClosed();
    let origin = Cu.getWebIDLCallerPrincipal().origin;
    return this._chain(async () => Cu.cloneInto(
      { type: "answer", sdp: await this._answerSdp(origin) }, this._win));
  }

  // (within the chain)
  async _answerSdp(origin) {
    this._checkState("create an answer", "have-remote-offer");
    let haveAssertion;
    if (this._localIdp.enabled) {
      haveAssertion = this._getIdentityAssertion(origin);
    }
    await this._getPermission();
    await this._certificateReady;
    let sdp = await new Promise((resolve, reject) => {
      this._onCreateAnswerSuccess = resolve;
      this._onCreateAnswerFailure = reject;
      this._impl.createAnswer();
    });
    if (haveAssertion) {
      await haveAssertion;
      sdp = this._localIdp.addIdentityAttribute(sdp);
    }
    return sdp;
  }

  async _getPermission() {
    if (!this._havePermission) {
      let privileged = this._isChrome ||
          Services.prefs.getBoolPref("media.navigator.permission.disabled");

      if (privileged) {
        this._havePermission = Promise.resolve();
      } else {
        this._havePermission = new Promise((resolve, reject) => {
          this._settlePermission = { allow: resolve, deny: reject };
          let outerId = this._win.QueryInterface(Ci.nsIInterfaceRequestor).
              getInterface(Ci.nsIDOMWindowUtils).outerWindowID;

          let chrome = new CreateOfferRequest(outerId, this._winID,
                                              this._globalPCListId, false);
          let request = this._win.CreateOfferRequest._create(this._win, chrome);
          Services.obs.notifyObservers(request, "PeerConnection:request", null);
        });
      }
    }
    return this._havePermission;
  }

  _sanityCheckSdp(sdp) {
    // The fippo butter finger filter AKA non-ASCII chars
    // Note: SDP allows non-ASCII character in the subject (who cares?)
    let pos = sdp.search(/[^\u0000-\u007f]/);
    if (pos != -1) {
      throw new this._win.DOMException(
          "SDP contains non ASCII characters at position " + pos,
          "OperationError");
    }
    if (!sdp) {
      throw new this._win.DOMException("Empty SDP", "OperationError");
    }
  }

  _refusePranswer(type) {
    if (type == "pranswer") {
      throw new this._win.DOMException("pranswer not yet implemented",
                                       "NotSupportedError");
    }
  }

  // Hands a description to the C++ side, in a task of its own: what changes
  // with it is told to the page by events, and none of them may come before
  // the page's call has returned. (within the chain)
  _applyDescription(side, type, sdp) {
    return new Promise((resolve, reject) => {
      this._queueTaskWithClosedCheck(() => {
        let offered = this._weOffered;
        if (type == "answer") {
          this._weOffered = side == "Remote";
        }
        let failed = e => {
          this._weOffered = offered;
          reject(e);
        };
        this._applying = type;
        this["_onSet" + side + "DescriptionSuccess"] = resolve;
        this["_onSet" + side + "DescriptionFailure"] = failed;
        try {
          this._impl["set" + side + "Description"](this._actions[type], sdp);
        } catch (e) {
          failed(e);
        }
      });
    });
  }

  // (within the chain, whose end looks at it anew)
  _descriptionApplied(type) {
    this._updateCanTrickle();
    if (type == "answer") {
      let now = this._ufrags(this.currentLocalDescription);
      let inForce = list => list.some(ufrag => now.includes(ufrag)) ? list : [];
      this._ufragsToReplace = inForce(this._ufragsToReplace);
      this._ufragsToRenew = inForce(this._ufragsToRenew);
    }
    this._negotiationNeeded = false;
    this.updateNegotiationNeeded();
  }

  setLocalDescription(desc, onSucc, onErr) {
    return this._auto(onSucc, onErr, () => this._setLocalDescription(desc));
  }

  _setLocalDescription({ type, sdp }) {
    this._refusePranswer(type);
    this._checkClosed();
    let origin = Cu.getWebIDLCallerPrincipal().origin;

    return this._chain(async () => {
      // With no type said it is the one that fits, and with no description the
      // one made now.
      if (!type) {
        type = ["stable", "have-local-offer"].includes(this.signalingState)
          ? "offer" : "answer";
      }
      if (type == "offer") {
        this._checkState("set a local offer", "stable", "have-local-offer");
        sdp = sdp || await this._offerSdp({}, origin);
      } else if (type == "answer") {
        this._checkState("set a local answer", "have-remote-offer");
        sdp = sdp || await this._answerSdp(origin);
      } else {
        this._checkState("roll back a local offer", "have-local-offer");
        sdp = "";
      }
      if (type != "rollback") {
        this._sanityCheckSdp(sdp);
      }
      await this._getPermission();
      await this._applyDescription("Local", type, sdp);
      this._descriptionApplied(type);
    });
  }

  async _validateIdentity(sdp, origin) {
    // Only run a single identity verification at a time.  We have to do this to
    // avoid problems with the fact that identity validation doesn't block the
    // resolution of setRemoteDescription().
    const validate = async () => {
      await this._lastIdentityValidation;
      const msg = await this._remoteIdp.verifyIdentityFromSDP(sdp, origin);
      // If this pc has an identity already, then the identity in sdp must match
      if (this._impl.peerIdentity &&
          (!msg || msg.identity !== this._impl.peerIdentity)) {
        throw new this._win.DOMException(
          "Peer Identity mismatch, expected: " + this._impl.peerIdentity,
          "OperationError");
      }
      if (msg) {
        // Set new identity and generate an event.
        this._impl.peerIdentity = msg.identity;
        this._resolvePeerIdentity(Cu.cloneInto({
          idp: this._remoteIdp.provider,
          name: msg.identity
        }, this._win));
      }
    };

    const haveValidation = validate();

    // Always eat errors on this chain
    this._lastIdentityValidation = haveValidation.catch(() => {});

    // If validation fails, we have some work to do. Fork it so it cannot
    // interfere with the validation chain itself, even if the catch function
    // throws.
    haveValidation.catch(e => {
      this._rejectPeerIdentity(e);
      // If we don't expect a specific peer identity, failure to get a valid
      // peer identity is not a terminal state, so replace the promise to
      // allow another attempt.
      if (!this._closed && !this._impl.peerIdentity) {
        this._resetPeerIdentityPromise();
      }
    });

    // Only wait for IdP validation if we need identity matching
    if (this._impl.peerIdentity) {
      await haveValidation;
    }
  }

  setRemoteDescription(desc, onSucc, onErr) {
    return this._auto(onSucc, onErr, () => this._setRemoteDescription(desc));
  }

  // rtcpMuxPolicy is "require": sound and pictures come with their reports or
  // not at all.
  _checkRtcpMux(sdp) {
    if (sdp.split(/^m=/m).slice(1)
           .some(section => /^(audio|video) 0*[1-9]/.test(section) &&
                            !/^a=rtcp-mux\s*$/m.test(section))) {
      throw new this._win.DOMException(
          "A media section of the far side has no a=rtcp-mux",
          "InvalidAccessError");
    }
  }

  _setRemoteDescription({ type, sdp }) {
    this._refusePranswer(type);
    this._checkClosed();
    // Get caller's origin before hitting the promise chain
    let origin = Cu.getWebIDLCallerPrincipal().origin;

    return this._chain(async () => {
      if (type == "offer") {
        this._checkState("set a remote offer", "stable", "have-local-offer",
                         "have-remote-offer");
      } else if (type == "answer") {
        this._checkState("set a remote answer", "have-local-offer");
      } else {
        this._checkState("roll back a remote offer", "have-remote-offer");
        sdp = "";
      }

      let haveSetRemote = (async () => {
        await this._getPermission();
        // The far side's offer goes before one of our own (JSEP: an implied rollback)
        if (type == "offer" && this.signalingState == "have-local-offer") {
          await this._applyDescription("Local", "rollback", "");
          this._updateCanTrickle();
        }
        if (type != "rollback") {
          this._sanityCheckSdp(sdp);
          this._checkRtcpMux(sdp);
        }
        await this._applyDescription("Remote", type, sdp);
      })();

      if (type != "rollback") {
        // Do setRemoteDescription and identity validation in parallel
        try {
          await this._validateIdentity(sdp, origin);
        } catch (e) {
          haveSetRemote.catch(() => {});
          throw e;
        }
      }
      await haveSetRemote;
      this._descriptionApplied(type);
    });
  }

  setIdentityProvider(provider, protocol, username) {
    this._checkClosed();
    this._localIdp.setIdentityProvider(provider, protocol, username);
  }

  async _getIdentityAssertion(origin) {
    await this._certificateReady;
    return this._localIdp.getIdentityAssertion(this._impl.fingerprint, origin);
  }

  getIdentityAssertion() {
    this._checkClosed();
    let origin = Cu.getWebIDLCallerPrincipal().origin;
    return this._win.Promise.resolve(this._chain(() =>
        this._getIdentityAssertion(origin)));
  }

  get canTrickleIceCandidates() {
    return this._canTrickle;
  }

  _updateCanTrickle() {
    let containsTrickle = section => {
      let lines = section.toLowerCase().split(/(?:\r\n?|\n)/);
      return lines.some(line => {
        let prefix = "a=ice-options:";
        if (line.substring(0, prefix.length) !== prefix) {
          return false;
        }
        let tokens = line.substring(prefix.length).split(" ");
        return tokens.some(x => x === "trickle");
      });
    };

    let desc = this.remoteDescription;
    if (!desc) {
      this._canTrickle = null;
      return;
    }

    let sections = desc.sdp.split(/(?:\r\n?|\n)m=/);
    let topSection = sections.shift();
    this._canTrickle =
      containsTrickle(topSection) || sections.every(containsTrickle);
  }

  _ufrags(description) {
    return description ? (description.sdp.match(/^a=ice-ufrag:.*$/mg) || []) : [];
  }

  // The username fragment in force for a description's media section
  _ufragOf(description, index) {
    let parts = description ? description.sdp.split(/^m=/m) : [""];
    let found = part => /^a=ice-ufrag:(\S+)/m.exec(part || "");
    let ufrag = found(parts[index + 1]) || found(parts[0]);
    return ufrag && ufrag[1];
  }

  _localUfrags() {
    return [...this._ufrags(this.currentLocalDescription),
            ...this._ufrags(this.pendingLocalDescription)];
  }

  restartIce() {
    if (this._closed) {
      return;
    }
    this._ufragsToReplace = this._localUfrags();
    this.updateNegotiationNeeded();
  }

  // An empty candidate, or none at all, is the end of the far side's: it goes
  // into its description and changes nothing else, the checks go on until one
  // holds. The C++ side finds the section it belongs to.
  addIceCandidate(cand, onSucc, onErr) {
    return this._auto(onSucc, onErr, () => this._addIceCandidate(cand || {}));
  }

  _addIceCandidate({ candidate = "", sdpMid = null, sdpMLineIndex = null,
                     usernameFragment = null }) {
    this._checkClosed();
    if (candidate && sdpMid === null && sdpMLineIndex === null) {
      throw new this._win.TypeError(
          "Invalid candidate (both sdpMid and sdpMLineIndex are null).");
    }
    return this._chain(async () => {
      if (!this.remoteDescription) {
        throw new this._win.DOMException(
            "setRemoteDescription needs to called before addIceCandidate",
            "InvalidStateError");
      }
      if (candidate &&
          !/^(a=)?candidate:\S+ \d+ \S+ \d+ \S+ \d+ typ \S+/i.test(candidate)) {
        throw new this._win.DOMException("Invalid candidate: " + candidate,
                                         "OperationError");
      }
      await new Promise((resolve, reject) => {
        this._onAddIceCandidateSuccess = resolve;
        this._onAddIceCandidateError = reject;
        this._impl.addIceCandidate(candidate, sdpMid || "",
                                   usernameFragment || "", sdpMLineIndex);
      });
    });
  }

  addStream(stream) {
    stream.getTracks().forEach(track => this.addTrack(track, stream));
  }

  // Firefox 59 wanted one stream; the specification takes any number, none too.
  addTrack(track, ...streams) {
    this._checkClosed();

    if (this._transceivers.some(
          transceiver => transceiver.sender.track == track)) {
      throw new this._win.DOMException("This track is already set on a sender.",
                                       "InvalidAccessError");
    }

    let transceiver = this._transceivers.find(transceiver => {
      return transceiver.sender.track == null &&
             transceiver.getKind() == track.kind &&
             !transceiver.stopped &&
             !transceiver.hasBeenUsedToSend();
    });

    if (transceiver) {
      transceiver.sender.setTrack(track);
      transceiver.sender.setStreams(...streams);
      if (transceiver.direction == "recvonly") {
        transceiver.setDirectionInternal("sendrecv");
      } else if (transceiver.direction == "inactive") {
        transceiver.setDirectionInternal("sendonly");
      }
    } else {
      transceiver = this._addTransceiverNoEvents(track, {
        streams,
        direction: "sendrecv"
      });
    }

    transceiver.setAddTrackMagic();
    transceiver.sync();
    this.updateNegotiationNeeded();
    return transceiver.sender;
  }

  removeTrack(sender) {
    this._checkClosed();

    sender.checkWasCreatedByPc(this.__DOM_IMPL__);

    let transceiver =
      this._transceivers.find(transceiver => transceiver.sender == sender);

    // If the transceiver was removed due to rollback, let it slide.
    if (!transceiver || transceiver.stopped || !sender.track) {
      return;
    }

    // (The engine's side too. By the transceiver, not by the track: a
    // replaceTrack() on its way has given that side another one already.)
    sender.setTrack(null);
    if (transceiver.direction == "sendrecv") {
      transceiver.setDirectionInternal("recvonly");
    } else if (transceiver.direction == "sendonly") {
      transceiver.setDirectionInternal("inactive");
    }

    transceiver.sync();
    this.updateNegotiationNeeded();
  }

  // What each picture (or sound) of a sender is to be like. A sound has no
  // size and no pictures a second: said of one, they are left out.
  _checkEncodings(kind, encodings) {
    let rids = new Set();
    for (let encoding of encodings) {
      let { rid } = encoding;
      if (rid === undefined ? encodings.length > 1
                            : !/^[A-Za-z0-9]{1,16}$/.test(rid) || rids.has(rid)) {
        throw new this._win.TypeError("Missing, invalid or duplicate rid");
      }
      rids.add(rid);
      if (kind == "audio") {
        delete encoding.scaleResolutionDownBy;
        delete encoding.maxFramerate;
      }
      if (encoding.scaleResolutionDownBy < 1.0) {
        throw new this._win.RangeError("scaleResolutionDownBy must be >= 1.0");
      }
      if (encoding.maxFramerate < 0) {
        throw new this._win.RangeError("maxFramerate must not be negative");
      }
    }
  }

  // The section of a description that belongs to a transceiver
  _sectionOf(description, mid, index) {
    let sections = description ? description.sdp.split(/\r?\n(?=m=)/).slice(1) : [];
    let at = sections.findIndex(s =>
      s.split(/\r?\n/).includes("a=mid:" + mid));
    // (a far side that names no sections: they stand in one order)
    return { index: at, lines: (sections[at < 0 ? index : at] || "").split(/\r?\n/) };
  }

  // What both ends agreed on for a transceiver, as getParameters says it: in
  // the words of the end that is to receive.
  _agreedParameters(transceiver, sending) {
    let kind = transceiver.getKind(), mid = transceiver.mid;
    let agreed = { codecs: [], headerExtensions: [],
                   rtcp: { reducedSize: false } };
    if (sending) {
      agreed.rtcp.cname = "";
    }
    let { currentLocalDescription, currentRemoteDescription } = this;
    if (mid === null || !currentLocalDescription || !currentRemoteDescription) {
      return agreed;
    }
    let local = this._sectionOf(currentLocalDescription, mid, -1);
    let remote = this._sectionOf(currentRemoteDescription, mid, local.index);
    let [hears, speaks] = sending ? [remote.lines, local.lines]
                                  : [local.lines, remote.lines];
    let types = lines => (lines[0] || "").split(" ").slice(3);
    let rest = (lines, start) => (lines.find(l => l.startsWith(start)) || "")
      .substring(start.length);
    const FIXED = { 0: "PCMU/8000", 8: "PCMA/8000", 9: "G722/8000" };
    for (let type of types(hears).filter(t => types(speaks).includes(t))) {
      let [name, clockRate, channels] =
        (rest(hears, "a=rtpmap:" + type + " ") || FIXED[type] || "").split("/");
      if (!name) {
        continue;
      }
      let codec = { payloadType: +type, mimeType: kind + "/" + name,
                    clockRate: +clockRate };
      if (kind == "audio") {
        codec.channels = +(channels || 1);
      }
      let fmtp = rest(hears, "a=fmtp:" + type + " ");
      if (fmtp) {
        codec.sdpFmtpLine = fmtp;
      }
      agreed.codecs.push(codec);
    }
    let extensions = (lines, not) => lines
      .map(l => l.match(/^a=extmap:(\d+)(?:\/(\w+))? (\S+)/))
      .filter(m => m && m[2] != not && m[2] != "inactive");
    let said = extensions(speaks, "recvonly").map(m => m[3]);
    agreed.headerExtensions = extensions(hears, "sendonly")
      .filter(m => said.includes(m[3]))
      .map(m => ({ uri: m[3], id: +m[1], encrypted: false }));
    agreed.rtcp.reducedSize = hears.includes("a=rtcp-rsize") &&
                              speaks.includes("a=rtcp-rsize");
    if (sending) {
      agreed.rtcp.cname = (local.lines.join("\n")
        .match(/^a=ssrc:\d+ cname:(.+)$/m) || ["", ""])[1];
    }
    return agreed;
  }

  _addTransceiverNoEvents(sendTrackOrKind, init) {
    let sendTrack = null;
    let kind;
    if (typeof(sendTrackOrKind) == "string") {
      kind = sendTrackOrKind;
      switch (kind) {
        case "audio":
        case "video":
          break;
        default:
          throw new this._win.TypeError("Invalid media kind");
      }
    } else {
      sendTrack = sendTrackOrKind;
      kind = sendTrack.kind;
    }

    let transceiverImpl = this._impl.createTransceiverImpl(kind, sendTrack);
    let transceiver = this._win.RTCRtpTransceiver._create(
        this._win,
        new RTCRtpTransceiver(this, transceiverImpl, init, kind, sendTrack));
    transceiver.sync();
    this._transceivers.push(transceiver);
    return transceiver;
  }

  _onTransceiverNeeded(kind, transceiverImpl) {
    let init = {direction: "recvonly"};
    let transceiver = this._win.RTCRtpTransceiver._create(
        this._win,
        new RTCRtpTransceiver(this, transceiverImpl, init, kind, null));
    transceiver.sync();
    this._transceivers.push(transceiver);
  }

  addTransceiver(sendTrackOrKind, init) {
    this._checkClosed();
    let kind = typeof(sendTrackOrKind) == "string" ? sendTrackOrKind
                                                   : sendTrackOrKind.kind;
    if (init && init.direction == "stopped") {
      throw new this._win.TypeError("A transceiver cannot begin stopped");
    }
    this._checkEncodings(kind, (init && init.sendEncodings) || []);
    let transceiver = this._addTransceiverNoEvents(sendTrackOrKind, init);
    this.updateNegotiationNeeded();
    return transceiver;
  }

  _syncTransceivers() {
    this._transceivers.forEach(transceiver => transceiver.sync());
  }

  // The names (rids) of the pictures one end says, in a section, that it sends
  // or wants: "a=simulcast:send 1;2 recv 3,4;~5". Of several choices for one the
  // first, and a name once (webrtc-pc issues 2769 and 2780).
  _ridsOf(lines, direction) {
    let line = lines.find(l => l.startsWith("a=simulcast:")) || "";
    let words = line.substring("a=simulcast:".length).trim().split(/\s+/);
    let list = words[words.indexOf(direction) + 1];
    if (!words.includes(direction) || !list || /^pt=/.test(list)) {
      return [];
    }
    let rids = list.replace(/^rid=/, "").split(";")
      .map(choices => choices.split(",")[0].replace(/^~/, ""));
    return [...new Set(rids)].slice(0, MAX_ENCODINGS);
  }

  // How many sizes a sender makes is agreed on like everything else: the far
  // side's offer may ask for some, an answer may leave some out.
  // https://w3c.github.io/webrtc-pc/#set-the-session-description
  _agreeEncodings(side, type) {
    if (!Services.prefs.getBoolPref("media.peerconnection.simulcast")) {
      return;
    }
    let remote = type == "offer" ? this.pendingRemoteDescription
                                 : this.currentRemoteDescription;
    let local = this.currentLocalDescription;
    if (side == "Local" && type != "answer") {
      return;   // (an offer of our own asks for nothing here)
    }
    for (let transceiver of this._transceivers) {
      if (transceiver.getKind() != "video") {
        continue;
      }
      let wanted = [], said = null;
      if (type != "rollback" && transceiver.mid !== null) {
        let ours = this._sectionOf(local, transceiver.mid, -1);
        wanted = this._ridsOf(
          this._sectionOf(remote, transceiver.mid, ours.index).lines, "recv");
        if (side == "Local") {
          said = this._ridsOf(ours.lines, "send");
        }
      }
      if (transceiver.sender.agreeEncodings(type, wanted, said)) {
        transceiver.sync();
      }
    }
  }

  // After a description: what the C++ side says of the transceivers. Those of
  // an offer that was taken back go.
  _takeOver() {
    this._syncTransceivers();
    for (let t of this._transceivers.filter(t => t.shouldRemove)) {
      // Their tracks leave the streams they were put in, too (when the rest of
      // the description has been taken in: _processTrackAdditionsAndRemovals).
      t.receiver.setStreamIds([]);
      t.receiver.setRemoteSendBit(false);
      this._takenBack.push(t);
      t.setStopped(true);
    }
    if (this._applying == "answer") {
      this._transceivers.filter(t => t.currentDirection == "stopped")
        .forEach(t => this._gone.add(t));
    }
    this._transceivers = this._transceivers.filter(t => !t.shouldRemove);
  }

  // https://w3c.github.io/webrtc-pc/#dfn-update-the-negotiation-needed-flag
  updateNegotiationNeeded() {
    if (this._operations.length) {
      this._updateNegotiationNeededOnEmptyChain = true;
      return;
    }
    this._queueTaskWithClosedCheck(() => {
      if (this._operations.length) {
        this._updateNegotiationNeededOnEmptyChain = true;
        return;
      }
      if (this.signalingState != "stable") {
        return;
      }
      if (!this._ufragsToReplace.length &&
          !this._impl.checkNegotiationNeeded()) {
        this._negotiationNeeded = false;
        return;
      }
      if (!this._negotiationNeeded) {
        this._negotiationNeeded = true;
        this.dispatchEvent(new this._win.Event("negotiationneeded"));
      }
    });
  }

  // What a description of the far side means for the tracks we receive: their
  // streams first, then what falls silent, then what is new.
  _processTrackAdditionsAndRemovals() {
    let postProcessing = {
      updateStreamFunctions: [],
      muteTracks: [],
      trackEvents: []
    };

    for (let transceiver of [...this._takenBack.splice(0),
                             ...this._transceivers]) {
      transceiver.receiver.processTrackAdditionsAndRemovals(transceiver,
                                                            postProcessing);
    }

    for (let f of postProcessing.updateStreamFunctions) {
      f();
    }

    for (let t of postProcessing.muteTracks) {
      t.mutedChanged(true);
    }

    for (let ev of postProcessing.trackEvents) {
      this.dispatchEvent(ev);
    }
  }

  // TODO(Bug 1241291): Legacy event, remove eventually
  _fireLegacyAddStreamEvents() {
    let streams = this._newStreams;
    this._newStreams = [];
    for (let stream of streams) {
      this.dispatchEvent(new this._win.MediaStreamEvent("addstream",
                                                        { stream }));
    }
  }

  _getOrCreateStream(id) {
    if (!this._receiveStreams.has(id)) {
      let stream = new this._win.MediaStream();
      stream.assignId(id);
      this._newStreams.push(stream);
      this._receiveStreams.set(id, stream);
    }

    return this._receiveStreams.get(id);
  }

  _insertDTMF(transceiverImpl, tones, duration, interToneGap) {
    return this._impl.insertDTMF(transceiverImpl, tones, duration, interToneGap);
  }

  _getDTMFToneBuffer(sender) {
    return this._impl.getDTMFToneBuffer(sender.__DOM_IMPL__);
  }

  _replaceTrack(transceiverImpl, withTrack) {
    this._impl.replaceTrackNoRenegotiation(transceiverImpl, withTrack);
  }

  close() {
    if (this._closed) {
      return;
    }
    if (!this._suppressEvents) {
      // What was agreed on last can be read afterwards. (Without this the
      // window may be gone already.)
      let { currentLocalDescription, pendingLocalDescription,
            currentRemoteDescription, pendingRemoteDescription } = this;
      this._descriptions = { currentLocalDescription, pendingLocalDescription,
                             currentRemoteDescription, pendingRemoteDescription };
    }
    this._closed = true;
    // The specification has these change with no event.
    this._connectionState = this._iceConnectionState = "closed";
    _globalPCList.notifyLifecycleObservers(this, "iceconnectionstatechange");
    if (!this._suppressEvents) {
      this._transceivers.forEach(transceiver => transceiver.setStopped(true));
    }
    this._localIdp.close();
    this._remoteIdp.close();
    this._impl.close();
    this._suppressEvents = true;
    delete this._pc;
  }

  getLocalStreams() {
    this._checkClosed();
    let localStreams = new Set();
    this._transceivers.forEach(transceiver => {
      transceiver.sender.getStreams().forEach(stream => {
        localStreams.add(stream);
      });
    });
    return [...localStreams.values()];
  }

  getRemoteStreams() {
    this._checkClosed();
    return [...this._receiveStreams.values()];
  }

  // One that was stopped stays until both sides have agreed on it.
  _presentTransceivers() {
    return this._transceivers.filter(t => !this._gone.has(t));
  }

  getSenders() {
    return this._presentTransceivers().map(({ sender }) => sender);
  }

  getReceivers() {
    return this._presentTransceivers().map(({ receiver }) => receiver);
  }

  mozSelectSsrc(receiver, ssrcIndex) {
    this._impl.selectSsrc(receiver.track, ssrcIndex);
  }

  getTransceivers() {
    return this._closed ? this._transceivers : this._presentTransceivers();
  }

  // One object for as long as the description stays the same
  _description(name, type) {
    let last = this._descriptions[name] || null;
    if (this._closed || !this._pc) {
      return last;
    }
    let sdp = this._pc[name];
    if (!sdp) {
      last = null;
    } else if (!last || last.sdp != sdp || last.type != type) {
      last = new this._win.RTCSessionDescription({ type, sdp });
    }
    this._descriptions[name] = last;
    return last;
  }

  get localDescription() {
    return this.pendingLocalDescription || this.currentLocalDescription;
  }

  get currentLocalDescription() {
    return this._description("currentLocalDescription",
                             this._weOffered ? "offer" : "answer");
  }

  get pendingLocalDescription() {
    return this._description("pendingLocalDescription", "offer");
  }

  get remoteDescription() {
    return this.pendingRemoteDescription || this.currentRemoteDescription;
  }

  get currentRemoteDescription() {
    return this._description("currentRemoteDescription",
                             this._weOffered ? "answer" : "offer");
  }

  get pendingRemoteDescription() {
    return this._description("pendingRemoteDescription", "offer");
  }

  get peerIdentity() { return this._peerIdentity; }
  get idpLoginUrl() { return this._localIdp.idpLoginUrl; }
  get id() { return this._impl.id; }
  set id(s) { this._impl.id = s; }
  get iceGatheringState() { return this._iceGatheringState; }
  get iceConnectionState() { return this._iceConnectionState; }
  get connectionState() { return this._connectionState; }

  get signalingState() {
    // checking for our local pc closed indication
    // before invoking the pc methods.
    if (this._closed) {
      return "closed";
    }
    return {
      "SignalingInvalid":            "",
      "SignalingStable":             "stable",
      "SignalingHaveLocalOffer":     "have-local-offer",
      "SignalingHaveRemoteOffer":    "have-remote-offer",
      "SignalingHaveLocalPranswer":  "have-local-pranswer",
      "SignalingHaveRemotePranswer": "have-remote-pranswer",
      "SignalingClosed":             "closed"
    }[this._impl.signalingState];
  }

  changeIceGatheringState(state) {
    this._iceGatheringState = state;
    _globalPCList.notifyLifecycleObservers(this, "icegatheringstatechange");
    this.dispatchEvent(new this._win.Event("icegatheringstatechange"));
  }

  changeIceConnectionState(state) {
    if (state != this._iceConnectionState) {
      this._iceConnectionState = state;
      _globalPCList.notifyLifecycleObservers(this, "iceconnectionstatechange");
      this.dispatchEvent(new this._win.Event("iceconnectionstatechange"));
      this.updateConnectionState();
    }
  }

  // connectionState is not in Firefox 59. It follows from the ICE state and
  // from the states of the DTLS transports taken together, as
  // https://w3c.github.io/webrtc-pc/#rtcpeerconnectionstate-enum says:
  // failed if either failed; disconnected if ICE is; new while both are new
  // (or closed); connecting while either is still on its way; else connected.
  updateConnectionState() {
    if (this._closed || !this._pc) {
      return;
    }
    let ice = this._iceConnectionState;
    let dtls = this._pc.dtlsState;
    let state;
    if (ice == "failed" || dtls == "Failed") {
      state = "failed";
    } else if (ice == "disconnected") {
      state = "disconnected";
    } else if ((ice == "new" || ice == "closed") &&
               (dtls == "New" || dtls == "Closed")) {
      state = "new";
    } else if (ice == "new" || ice == "checking" ||
               dtls == "New" || dtls == "Connecting") {
      state = "connecting";
    } else {
      state = "connected";
    }
    if (state != this._connectionState) {
      this._connectionState = state;
      this.dispatchEvent(new this._win.Event("connectionstatechange"));
    }
  }

  getStats(selector, onSucc, onErr) {
    let isLegacy = (typeof onSucc) == "function";
    if (isLegacy &&
        this._warnDeprecatedStatsCallbacksNullable.warn) {
      this._warnDeprecatedStatsCallbacksNullable.warn();
      this._warnDeprecatedStatsCallbacksNullable.warn = null;
    }
    return this._auto(onSucc, onErr, () => this._getStats(selector, isLegacy));
  }

  async _getStats(selector, isLegacy) {
    if (selector) {
      let senders = this._transceivers.filter(t => t.sender.track == selector);
      let receivers = this._transceivers.filter(t => t.receiver.track == selector);
      if (senders.length + receivers.length != 1) {
        throw new this._win.DOMException(
            "The track belongs to no sender or receiver of this connection, " +
            "or to several", "InvalidAccessError");
      }
    }
    return this._queryStats(
      selector && (this._transceivers.some(t => t.sender.track == selector)
        ? { sender: this._transceivers.find(t => t.sender.track == selector).sender }
        : { receiver:
            this._transceivers.find(t => t.receiver.track == selector).receiver }),
      isLegacy);
  }

  // What a report says besides C++'s counts (see RTCStatsReport.jsm)
  _statsCall() {
    if (this._closed) {
      return null;
    }
    let sections = [];
    let description = this.currentLocalDescription || this.localDescription;
    if (description) {
      let [head, ...bodies] = description.sdp.split(/\r?\n(?=m=)/);
      let word = (text, pattern) => (text.match(pattern) || [])[1];
      let bundle = (word(head, /^a=group:BUNDLE (.+)$/m) || "").split(" ");
      let mids = bodies.map(body => word(body, /^a=mid:(\S+)/m));
      sections = bodies.map((body, level) => ({
        mid: mids[level],
        transceiver: mids[level] === undefined ? undefined
          : this._transceivers.find(t => t.mid === mids[level]),
        transport: bundle.includes(mids[level]) ? mids.indexOf(bundle[0]) : level,
        ufrag: word(body, /^a=ice-ufrag:(\S+)/m) ||
               word(head, /^a=ice-ufrag:(\S+)/m)
      }));
    }
    return {
      sections,
      codecs: (transceiver, sending) =>
        this._agreedParameters(transceiver, sending).codecs,
      sources: this._transceivers.filter(t => t.sender.track)
        .map(t => ({ track: t.sender.track, kind: t.sender.track.kind })),
      channels: this._channels,
      dtlsState: String(this._pc.dtlsState).toLowerCase(),
      iceState: this._iceConnectionState
    };
  }

  // Every data channel this connection had, for the statistics. One that is
  // closed for good is let go of: its last counts stay.
  _rememberChannel(channel) {
    this._channels = this._channels.map(c => {
      if (c.readyState != "closed" || c.counted) {
        return c;
      }
      let { label, protocol, id, readyState, wasOpen, messagesSent, bytesSent,
            messagesReceived, bytesReceived } = c;
      return { label, protocol, id, readyState, wasOpen, messagesSent, bytesSent,
               messagesReceived, bytesReceived, counted: true };
    });
    this._channels.push(channel);
    return channel;
  }

  _statsReport(dict, selector) {
    let chromeobj = new RTCStatsReport(this._win, dict, this._statsCall(), selector);
    let webidlobj = this._win.RTCStatsReport._create(this._win, chromeobj);
    chromeobj.makeStatsPublic(this._warnDeprecatedStatsCallbacksNullable &&
                              this._warnDeprecatedStatsAccessNullable,
                              this._onGetStatsIsLegacy);
    return webidlobj;
  }

  // The C++ side answers one question at a time. (They are no operations of
  // the chain, and a closed connection answers too.)
  _queryStats(selector, isLegacy) {
    let query = () => new Promise((resolve, reject) => {
      this._onGetStatsIsLegacy = isLegacy;
      this._onGetStatsSelector = selector;
      this._onGetStatsSuccess = resolve;
      this._onGetStatsFailure = reject;
      if (this._closed) {
        resolve(this._statsReport({ pcid: "" }));
      } else {
        this._impl.getStats(null);
      }
    });
    if (this._closed) {
      return query(); // one that was under way is never answered
    }
    let p = this._statsChain.then(query);
    this._statsChain = p.catch(() => {});
    return p;
  }

  createDataChannel(label, { maxRetransmits, maxPacketLifeTime, ordered,
                             negotiated, id, protocol } = {}) {
    this._checkClosed();
    let refuse = why => {
      throw new this._win.TypeError("createDataChannel: " + why);
    };
    if (maxPacketLifeTime !== undefined && maxRetransmits !== undefined) {
      refuse("both maxPacketLifeTime and maxRetransmits cannot be provided");
    }
    if (negotiated && (id === undefined || id == 0xFFFF)) {
      refuse("a negotiated channel needs an id below 65535");
    }
    if (this._byteLength(label) > 0xFFFF || this._byteLength(protocol) > 0xFFFF) {
      refuse("the label or the protocol is too long");
    }
    // Must determine the type where we still know if entries are undefined.
    let type;
    if (maxPacketLifeTime !== undefined) {
      type = Ci.IPeerConnection.kDataChannelPartialReliableTimed;
    } else if (maxRetransmits !== undefined) {
      type = Ci.IPeerConnection.kDataChannelPartialReliableRexmit;
    } else {
      type = Ci.IPeerConnection.kDataChannelReliable;
    }
    // Synchronous since it doesn't block.
    let dataChannel;
    try {
      dataChannel =
        this._impl.createDataChannel(label, protocol, type, !ordered,
                                     maxPacketLifeTime || 0, maxRetransmits || 0,
                                     negotiated, negotiated ? id : 0xFFFF);
    } catch (e) {
      // (what the C++ side throws does not pass through to the page)
      throw new this._win.DOMException("The id of the channel is in use",
                                       "OperationError");
    }

    // Spec says to only do this if this is the first DataChannel created,
    // but the c++ code that does the "is negotiation needed" checking will
    // only ever return true on the first one.
    this.updateNegotiationNeeded();

    return this._rememberChannel(dataChannel);
  }
}
setupPrototype(RTCPeerConnection, {
  classID: PC_CID,
  contractID: PC_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports,
                                         Ci.nsIDOMGlobalPropertyInitializer]),
  _actions: {
    offer: Ci.IPeerConnection.kActionOffer,
    answer: Ci.IPeerConnection.kActionAnswer,
    pranswer: Ci.IPeerConnection.kActionPRAnswer,
    rollback: Ci.IPeerConnection.kActionRollback,
  },
});

// This is a separate class because we don't want to expose it to DOM.

class PeerConnectionObserver {
  init(win) {
    this._win = win;
  }

  __init(dompc) {
    this._dompc = dompc._innerObject;
  }

  newError(message, code) {
    // These strings must match those defined in the WebRTC spec.
    const reasonName = [
      "",
      "OperationError",
      "OperationError", // kInvalidCandidate
      "OperationError",
      "InvalidStateError",
      "OperationError", // kInvalidSessionDescription
      "OperationError", // kIncompatibleSessionDescription
      "OperationError",
      "OperationError",
      "OperationError", // kInternalError
      "InvalidModificationError",
      "InvalidAccessError"
    ];
    let name = reasonName[Math.min(code, reasonName.length - 1)];
    return new this._dompc._win.DOMException(message, name);
  }

  dispatchEvent(event) {
    this._dompc.dispatchEvent(event);
  }

  onCreateOfferSuccess(sdp) {
    this._dompc._onCreateOfferSuccess(sdp);
  }

  onCreateOfferError(code, message) {
    this._dompc._onCreateOfferFailure(this.newError(message, code));
  }

  onCreateAnswerSuccess(sdp) {
    this._dompc._onCreateAnswerSuccess(sdp);
  }

  onCreateAnswerError(code, message) {
    this._dompc._onCreateAnswerFailure(this.newError(message, code));
  }

  onSetLocalDescriptionSuccess() {
    this._dompc._takeOver();
    this._dompc._agreeEncodings("Local", this._dompc._applying);
    this._dompc._onSetLocalDescriptionSuccess();
  }

  onSetRemoteDescriptionSuccess() {
    let pc = this._dompc;
    pc._takeOver();
    pc._agreeEncodings("Remote", pc._applying);
    pc._processTrackAdditionsAndRemovals();
    pc._fireLegacyAddStreamEvents();
    pc._onSetRemoteDescriptionSuccess();
  }

  onSetLocalDescriptionError(code, message) {
    this._dompc._onSetLocalDescriptionFailure(this.newError(message, code));
  }

  onSetRemoteDescriptionError(code, message) {
    this._dompc._onSetRemoteDescriptionFailure(this.newError(message, code));
  }

  onAddIceCandidateSuccess() {
    this._dompc._onAddIceCandidateSuccess();
  }

  onAddIceCandidateError(code, message) {
    this._dompc._onAddIceCandidateError(this.newError(message, code));
  }

  onIceCandidate(sdpMLineIndex, sdpMid, candidate) {
    let win = this._dompc._win;
    if (candidate) {
      if (candidate.includes(" typ relay ")) {
        this._dompc._iceGatheredRelayCandidates = true;
      }
      // (the credentials it belongs to stand in the description, not in it)
      let usernameFragment =
        this._dompc._ufragOf(this._dompc.localDescription, sdpMLineIndex);
      candidate = new win.RTCIceCandidate({ candidate, sdpMid, sdpMLineIndex,
                                            usernameFragment });
    } else {
      candidate = null;

    }
    this.dispatchEvent(new win.RTCPeerConnectionIceEvent("icecandidate",
                                                         { candidate }));
  }

  // This method is primarily responsible for updating iceConnectionState.
  // This state is defined in the WebRTC specification as follows:
  //
  // iceConnectionState:
  // -------------------
  //   new           Any of the RTCIceTransports are in the new state and none
  //                 of them are in the checking, failed or disconnected state.
  //
  //   checking      Any of the RTCIceTransports are in the checking state and
  //                 none of them are in the failed or disconnected state.
  //
  //   connected     All RTCIceTransports are in the connected, completed or
  //                 closed state and at least one of them is in the connected
  //                 state.
  //
  //   completed     All RTCIceTransports are in the completed or closed state
  //                 and at least one of them is in the completed state.
  //
  //   failed        Any of the RTCIceTransports are in the failed state.
  //
  //   disconnected  Any of the RTCIceTransports are in the disconnected state
  //                 and none of them are in the failed state.
  //
  //   closed        All of the RTCIceTransports are in the closed state.

  handleIceConnectionStateChange(iceConnectionState) {
    let pc = this._dompc;
    if (pc.iceConnectionState === iceConnectionState) {
      return;
    }
    if (iceConnectionState === "failed") {
      if (!pc._hasStunServer) {
        pc.logError("ICE failed, add a STUN server and see about:webrtc for more details");
      } else if (!pc._hasTurnServer) {
        pc.logError("ICE failed, add a TURN server and see about:webrtc for more details");
      } else if (pc._hasTurnServer && !pc._iceGatheredRelayCandidates) {
        pc.logError("ICE failed, your TURN server appears to be broken, see about:webrtc for more details");
      } else {
        pc.logError("ICE failed, see about:webrtc for more details");
      }
    }

    pc.changeIceConnectionState(iceConnectionState);
  }

  // This method is responsible for updating iceGatheringState. This
  // state is defined in the WebRTC specification as follows:
  //
  // iceGatheringState:
  // ------------------
  //   new        The object was just created, and no networking has occurred
  //              yet.
  //
  //   gathering  The ICE agent is in the process of gathering candidates for
  //              this RTCPeerConnection.
  //
  //   complete   The ICE agent has completed gathering. Events such as adding
  //              a new interface or a new TURN server will cause the state to
  //              go back to gathering.
  //
  handleIceGatheringStateChange(gatheringState) {
    let pc = this._dompc;
    if (pc.iceGatheringState === gatheringState) {
      return;
    }
    pc.changeIceGatheringState(gatheringState);
  }

  onStateChange(state) {
    if (this._dompc._closed) {
      return; // none of these has an event then
    }
    switch (state) {
      case "SignalingState":
        this._dompc._takeOver();
        this.dispatchEvent(new this._win.Event("signalingstatechange"));
        break;

      case "IceConnectionState":
        this.handleIceConnectionStateChange(this._dompc._pc.iceConnectionState);
        break;

      case "IceGatheringState":
        this.handleIceGatheringStateChange(this._dompc._pc.iceGatheringState);
        break;

      case "DtlsState":
        this._dompc.updateConnectionState();
        break;

      default:
        this._dompc.logWarning("Unhandled state type: " + state);
        break;
    }
  }

  onGetStatsSuccess(dict) {
    let pc = this._dompc;
    pc._onGetStatsSuccess(pc._statsReport(dict, pc._onGetStatsSelector));
  }

  onGetStatsError(code, message) {
    this._dompc._onGetStatsFailure(this.newError(message, code));
  }

  onTransceiverNeeded(kind, transceiverImpl) {
    this._dompc._onTransceiverNeeded(kind, transceiverImpl);
  }

  notifyDataChannel(channel) {
    this._dompc._rememberChannel(channel);
    this.dispatchEvent(new this._dompc._win.RTCDataChannelEvent("datachannel",
                                                                { channel }));
  }

  onDTMFToneChange(track, tone) {
    var pc = this._dompc;
    var sender = pc.getSenders().find(sender => sender.track == track);
    if (!sender || !sender.dtmf) {
      return;
    }
    sender.dtmf.dispatchEvent(new pc._win.RTCDTMFToneChangeEvent("tonechange",
                                                                 { tone }));
  }

  syncTransceivers() {
    this._dompc._syncTransceivers();
  }
}
setupPrototype(PeerConnectionObserver, {
  classID: PC_OBS_CID,
  contractID: PC_OBS_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports,
                                         Ci.nsIDOMGlobalPropertyInitializer])
});

class RTCPeerConnectionStatic {
  init(win) {
    this._winID = win.QueryInterface(Ci.nsIInterfaceRequestor)
      .getInterface(Ci.nsIDOMWindowUtils).currentInnerWindowID;
  }

  registerPeerConnectionLifecycleCallback(cb) {
    _globalPCList._registerPeerConnectionLifecycleCallback(this._winID, cb);
  }
}
setupPrototype(RTCPeerConnectionStatic, {
  classID: PC_STATIC_CID,
  contractID: PC_STATIC_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports,
                                         Ci.nsIDOMGlobalPropertyInitializer])
});

class RTCDTMFSender {
  constructor(sender) {
    this._sender = sender;
  }

  get toneBuffer() {
    return this._sender._pc._getDTMFToneBuffer(this._sender);
  }

  get ontonechange() {
    return this.__DOM_IMPL__.getEventHandler("ontonechange");
  }

  set ontonechange(handler) {
    this.__DOM_IMPL__.setEventHandler("ontonechange", handler);
  }

  insertDTMF(tones, duration, interToneGap) {
    this._sender._pc._checkClosed();
    this._sender._transceiver.insertDTMF(tones, duration, interToneGap);
  }
}
setupPrototype(RTCDTMFSender, {
  classID: PC_DTMF_SENDER_CID,
  contractID: PC_DTMF_SENDER_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports])
});

class RTCRtpSender {
  constructor(pc, transceiverImpl, transceiver, track, kind,
              { streams = [], sendEncodings = [] }) {
    let dtmf = kind == "audio"
      ? pc._win.RTCDTMFSender._create(pc._win, new RTCDTMFSender(this)) : null;
    let encodings = sendEncodings.map(
      encoding => Object.assign({ active: true }, encoding));
    if (!encodings.length) {
      encodings = [{ active: true }];
    } else if (kind == "audio" ||
               !Services.prefs.getBoolPref("media.peerconnection.simulcast")) {
      encodings.length = 1;
    }
    encodings.length = Math.min(encodings.length, MAX_ENCODINGS);
    if (kind == "video") {
      // Where none says how large it is to be, each is half the one after it
      let none = !encodings.some(e => e.scaleResolutionDownBy !== undefined);
      encodings.forEach((e, i) => {
        if (e.scaleResolutionDownBy === undefined) {
          e.scaleResolutionDownBy = none ? 2 ** (encodings.length - i - 1) : 1.0;
        }
      });
    }

    Object.assign(this, {
      _pc: pc,
      _transceiverImpl: transceiverImpl,
      _transceiver: transceiver,
      track,
      _streams: streams,
      // Firefox 59 had nothing here until setParameters; the specification
      // has one encoding from the start, and callers read it unguarded.
      _encodings: encodings,
      _beforeOffer: null,     // what an offer's wish for several stands over
      _parametersGiven: null, // what getParameters said last, while it holds
      dtmf });
  }

  agreeEncodings(type, wanted, said) {
    let before = this._encodings;
    if (type == "answer") {
      this._agree(wanted, said);
    } else {
      // (an offer in the place of another one, or taken back)
      if (this._beforeOffer) {
        this._encodings = this._beforeOffer;
        this._beforeOffer = null;
      }
      this._propose(wanted);
    }
    if (this._encodings === before) {
      return false;
    }
    this._parametersGiven = null;
    return true;
  }

  // The far side offers to take pictures of these names. Only a sender with one
  // that has no name yet can become one of several.
  _propose(rids) {
    if (!rids.length || this._encodings.length != 1 ||
        this._encodings[0].rid !== undefined) {
      return;
    }
    this._beforeOffer = this._encodings;
    this._encodings = rids.map((rid, i) =>
      ({ rid, active: true,
         scaleResolutionDownBy: 2 ** (rids.length - i - 1) }));
  }

  // The answer is there. What is not wanted goes, and what our own answer left
  // out; where nothing would be left the first stays. (JsepTrack's
  // CreateEncodings does the same with what it has.)
  _agree(wanted, said) {
    let proposed = this._beforeOffer;
    this._beforeOffer = null;
    if (this._encodings.length < 2) {
      return;
    }
    let left = this._encodings.filter(({ rid }) => wanted.includes(rid));
    if (said && said.length) {
      left = left.filter(({ rid }) => said.includes(rid));
    } else if (said && left.length > 1) {
      // Our own answer took one picture (its codec is made in one size only):
      // where the names were the offer's, that is the whole one as before it.
      left = proposed || left.slice(0, 1);
    }
    if (left.length != this._encodings.length) {
      this._encodings = left.length ? left : [this._encodings[0]];
    }
  }

  replaceTrack(withTrack) {
    return this._pc._async(() => {
      if (withTrack && (withTrack.kind != this._transceiver.getKind())) {
        throw new this._pc._win.TypeError(
            "Cannot replaceTrack with a different kind!");
      }
      this._pc._checkClosed();
      return this._pc._chain(() => this._replaceTrack(withTrack));
    });
  }

  // (within the chain)
  async _replaceTrack(withTrack) {
    if (this._transceiver.stopped) {
      throw new this._pc._win.DOMException(
          "Cannot call replaceTrack when transceiver is stopped",
          "InvalidStateError");
    }

    // Updates the track on the MediaPipeline; this is needed whether or not
    // we've associated this transceiver, the spec language notwithstanding.
    // Synchronous, and will throw on failure.
    this._pc._replaceTrack(this._transceiverImpl, withTrack);
    this._given = withTrack;

    let setTrack = () => {
      if (this._given !== withTrack && !this._transceiver.stopped) {
        this.setTrack(withTrack); // removeTrack() came in between
      }
      this.track = withTrack;
      this._transceiver.sync();
    };

    // In a task of its own, whether or not the transceiver is associated: the
    // specification had the latter take the track at once, and has not since
    // (addTrack() right after replaceTrack(null) must not find a sender free).
    await this._pc._queueTaskWithClosedCheck(setTrack);
  }

  setParameters(parameters) {
    return this._pc._win.Promise.resolve(this._setParameters(parameters));
  }

  async _setParameters(parameters) {
    let { _win: win } = this._pc;
    this._pc._checkClosed();

    if (this._transceiver.stopped) {
      throw new win.DOMException(
          "This sender's transceiver is stopped", "InvalidStateError");
    }

    let kind = this._transceiver.getKind();
    let { transactionId, encodings } = parameters;
    if (!encodings) {
      throw new win.TypeError(
          "Missing required 'encodings' member of RTCRtpSendParameters");
    }
    this._pc._checkEncodings(kind, encodings);

    // Firefox takes a change that no getParameters stood just before (its pages
    // were written so, from before there were transactions), and so does this:
    // the wish can be carried out. Another number of encodings cannot, once a
    // description has said how many there are, nor other codecs.
    let given = this._parametersGiven;
    let changed = this._transceiver.mid !== null &&
      (encodings.length != this._encodings.length ||
       encodings.some((e, i) => e.rid !== this._encodings[i].rid));
    if (given && given.transactionId === transactionId) {
      // (a dictionary's members come in another order than they were said)
      let flat = list => JSON.stringify((list || []).map(
        o => Object.keys(o).filter(k => o[k] !== undefined).sort()
          .map(k => [k, o[k]])));
      changed = changed || encodings.length != given.encodings.length ||
        encodings.some((e, i) => e.rid !== given.encodings[i].rid) ||
        flat(parameters.codecs) != flat(given.codecs) ||
        flat(parameters.headerExtensions) != flat(given.headerExtensions) ||
        flat([parameters.rtcp || {}]) != flat([given.rtcp]);
    }
    if (!encodings.length || changed) {
      throw new win.DOMException("Only what is said of each encoding may be changed",
                                 "InvalidModificationError");
    }

    for (let encoding of encodings) {
      if (encoding.active === undefined) {
        encoding.active = true;
      }
      if (kind == "video" && encoding.scaleResolutionDownBy === undefined) {
        encoding.scaleResolutionDownBy = 1.0;
      }
    }

    let associated = this._transceiver.mid !== null;
    await this._pc._queueTaskWithClosedCheck(() => {
      // (an answer or a rollback may have come in between, and left fewer)
      this._encodings = !associated ? encodings : this._encodings.map(
        now => encodings.find(({ rid }) => rid === now.rid) || now);
      this._parametersGiven = null;
      this._transceiver.sync();
    });
  }

  // What holds now is said once for all who ask in one turn of the page.
  getParameters() {
    if (!this._parametersGiven) {
      let given = Object.assign(
        { transactionId: String(++gTransactions),
          encodings: this._encodings.map(e => Object.assign({}, e)) },
        this._pc._agreedParameters(this._transceiver, true));
      this._parametersGiven = given;
      this._pc._win.setTimeout(() => {
        if (this._parametersGiven == given) {
          this._parametersGiven = null;
        }
      }, 0);
    }
    return this._parametersGiven;
  }

  // (chrome's only)
  getCurrentParameters() {
    return { encodings: this._encodings };
  }

  setStreams(...streams) {
    this._pc._checkClosed();
    this._streams = [...new Set(streams)];
    this._transceiver.sync();
    this._pc.updateNegotiationNeeded();
  }

  getStreams() {
    return this._streams;
  }

  setTrack(track) {
    // As Firefox 59 had it, only JS learned of the track here, so one added
    // to a transceiver that a remote offer had made was never sent (Mozilla
    // mended that later). The transceiver's own send track follows.
    this._pc._replaceTrack(this._transceiverImpl, track);
    this._given = this.track = track;
  }

  getStats() {
    return this._pc._async(
      async () => this.track ? this._pc._queryStats({ sender: this._transceiver.sender }, false)
                             : this._pc._statsReport({ pcid: "" }));
  }

  checkWasCreatedByPc(pc) {
    if (pc != this._pc.__DOM_IMPL__) {
      throw new this._pc._win.DOMException(
          "This sender was not created by this PeerConnection",
          "InvalidAccessError");
    }
  }
}
setupPrototype(RTCRtpSender, {
  classID: PC_SENDER_CID,
  contractID: PC_SENDER_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports])
});

class RTCRtpReceiver {
  constructor(pc, transceiverImpl, transceiver) {
    // We do not set the track here; that is done when _transceiverImpl is set
    Object.assign(this,
        {
          _pc: pc,
          _transceiverImpl: transceiverImpl,
          _transceiver: transceiver,
          track: transceiverImpl.getReceiveTrack(),
          streamIds: [],
          _remoteSetSendBit: false,
          _ontrackFired: false
        });
  }

  // TODO(bug 1401983): Create a getStats binding on TransceiverImpl, and use
  // that here.
  getStats() {
    return this._pc._async(
      async () => this._pc._queryStats({ receiver: this._transceiver.receiver }, false));
  }

  getParameters() {
    return this._pc._agreedParameters(this._transceiver, false);
  }

  // Whose sound or picture came within the last ten seconds, the latest first
  getContributingSources() {
    return this._transceiverImpl.getRtpSources(true);
  }

  getSynchronizationSources() {
    return this._transceiverImpl.getRtpSources(false);
  }

  // Used by _transceiverImpl.syncWithJS
  setStreamIds(streamIds) {
    this.streamIds = streamIds;
  }

  // Used by _transceiverImpl.syncWithJS
  setRemoteSendBit(sendBit) {
    this._remoteSetSendBit = sendBit;
  }

  // (as Firefox 60 has it)
  processTrackAdditionsAndRemovals(transceiver,
                                   { updateStreamFunctions, muteTracks,
                                     trackEvents }) {
    let win = this._pc._win;
    let streamsWithTrack = this.streamIds
      .map(id => this._pc._getOrCreateStream(id));

    let streamsWithoutTrack = [...this._pc._receiveStreams.values()]
      .filter(s => !streamsWithTrack.includes(s));

    updateStreamFunctions.push(...streamsWithTrack.map(stream => () => {
      if (!stream.getTracks().includes(this.track)) {
        stream.addTrack(this.track);
        // Adding tracks from JS does not result in the stream getting
        // onaddtrack, so we need to do that here.
        stream.dispatchEvent(
            new win.MediaStreamTrackEvent("addtrack", { track: this.track }));
      }
    }));

    updateStreamFunctions.push(...streamsWithoutTrack.map(stream => () => {
      // Content JS might remove this track from the stream before this function fires (ugh)
      if (stream.getTracks().includes(this.track)) {
        stream.removeTrack(this.track);
        // Removing tracks from JS does not result in the stream getting
        // onremovetrack, so we need to do that here.
        stream.dispatchEvent(
            new win.MediaStreamTrackEvent("removetrack", { track: this.track }));
      }
    }));

    if (!this._remoteSetSendBit) {
      // remote used "recvonly" or "inactive"
      this._ontrackFired = false;
      if (!this.track.muted) {
        muteTracks.push(this.track);
      }
    } else if (!this._ontrackFired) {
      // remote used "sendrecv" or "sendonly", and we haven't fired ontrack
      this._ontrackFired = true;
      trackEvents.push(new win.RTCTrackEvent("track", {
        receiver: this.__DOM_IMPL__,
        track: this.track,
        streams: streamsWithTrack,
        transceiver }));

      // Fire legacy event as well for a little bit.
      trackEvents.push(new win.MediaStreamTrackEvent("addtrack",
                                                     { track: this.track }));
    }
  }
}
setupPrototype(RTCRtpReceiver, {
  classID: PC_RECEIVER_CID,
  contractID: PC_RECEIVER_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports])
});

class RTCRtpTransceiver {
  constructor(pc, transceiverImpl, init, kind, sendTrack) {
    let receiver = pc._win.RTCRtpReceiver._create(
        pc._win, new RTCRtpReceiver(pc, transceiverImpl, this));
    let sender = pc._win.RTCRtpSender._create(
        pc._win, new RTCRtpSender(pc, transceiverImpl, this, sendTrack, kind,
                                  init || {}));

    let direction = (init && init.direction) || "sendrecv";
    Object.assign(this,
        {
          _pc: pc,
          mid: null,
          sender,
          receiver,
          stopped: false,
          _direction: direction,
          currentDirection: null,
          _remoteTrackId: null,
          addTrackMagic: false,
          shouldRemove: false,
          _hasBeenUsedToSend: false,
          // the receiver starts out without a track, so record this here
          _kind: kind,
          _transceiverImpl: transceiverImpl
        });
  }

  set direction(direction) {
    this._pc._checkClosed();

    if (this.stopped) {
      throw new this._pc._win.DOMException("Transceiver is stopped!",
                                           "InvalidStateError");
    }

    if (direction == "stopped") {
      throw new this._pc._win.TypeError("stop() stops a transceiver");
    }

    if (this._direction == direction) {
      return;
    }

    this._direction = direction;
    this.sync();
    this._pc.updateNegotiationNeeded();
  }

  get direction() {
    return this.stopped ? "stopped" : this._direction;
  }

  setDirectionInternal(direction) {
    this._direction = direction;
  }

  stop() {
    this._pc._checkClosed();

    if (this.stopped) {
      return;
    }

    this.setStopped();
    this.sync();
    this._pc.updateNegotiationNeeded();
  }

  setCodecPreferences(codecs) {
    let refuse = why => {
      throw new this._pc._win.DOMException(why, "InvalidModificationError");
    };
    let mode = line => (/packetization-mode=(\d)/.exec(line) || [0, 0])[1];
    let known = this._pc._win.RTCRtpReceiver.getCapabilities(this._kind).codecs;
    let same = (a, b) =>
      a.mimeType.toLowerCase() == b.mimeType.toLowerCase() &&
      a.clockRate == b.clockRate && a.channels == b.channels &&
      (a.sdpFmtpLine || "") == (b.sdpFmtpLine || "");
    let words = [], media = false;
    for (let codec of codecs) {
      if (!known.some(other => same(codec, other))) {
        refuse("This is none of the codecs there are: " + codec.mimeType);
      }
      let name = codec.mimeType.toLowerCase().replace(/^.*\//, "");
      media = media || !["rtx", "red", "ulpfec", "flexfec-03", "cn",
                         "telephone-event"].includes(name);
      let word = name + "/" + codec.clockRate +
                 (name == "h264" ? "/" + mode(codec.sdpFmtpLine) : "");
      if (!words.includes(word)) {
        words.push(word);
      }
    }
    if (words.length && !media) {
      refuse("None of these codecs carries sound or a picture");
    }
    this._transceiverImpl.setCodecPreferences(words);
  }

  // |gone|: agreed on by a description (or the connection was closed)
  setStopped(gone) {
    this.stopped = true;
    if (gone) {
      this.currentDirection = "stopped";
    }
  }

  getKind() {
    return this._kind;
  }

  hasBeenUsedToSend() {
    return this._hasBeenUsedToSend;
  }

  setRemoteTrackId(webrtcTrackId) {
    this._remoteTrackId = webrtcTrackId;
  }

  remoteTrackIdIs(webrtcTrackId) {
    return this._remoteTrackId == webrtcTrackId;
  }

  getRemoteTrackId() {
    return this._remoteTrackId;
  }

  setAddTrackMagic() {
    this.addTrackMagic = true;
  }

  sync() {
    if (this._syncing) {
      throw new DOMException("Reentrant sync! This is a bug!", "InternalError");
    }
    this._syncing = true;
    this._transceiverImpl.syncWithJS(this.__DOM_IMPL__);
    this._syncing = false;
  }

  // Used by _transceiverImpl.syncWithJS, don't call sync again!
  setCurrentDirection(direction) {
    if (this.stopped) {
      return;
    }

    switch (direction) {
      case "sendrecv":
      case "sendonly":
        this._hasBeenUsedToSend = true;
        break;
      default:
    }

    this.currentDirection = direction;
  }

  // Used by _transceiverImpl.syncWithJS, don't call sync again!
  setMid(mid) {
    this.mid = mid;
  }

  // Used by _transceiverImpl.syncWithJS, don't call sync again!
  unsetMid() {
    this.mid = null;
  }

  insertDTMF(tones, duration, interToneGap) {
    if (this.stopped) {
      throw new this._pc._win.DOMException("Transceiver is stopped!",
                                           "InvalidStateError");
    }

    if (!this.sender.track) {
      throw new this._pc._win.DOMException("RTCRtpSender has no track",
                                           "InvalidStateError");
    }

    duration = Math.max(40, Math.min(duration, 6000));
    if (interToneGap < 30) interToneGap = 30;

    tones = tones.toUpperCase();

    if (tones.match(/[^0-9A-D#*,]/)) {
      throw new this._pc._win.DOMException("Invalid DTMF characters",
                                           "InvalidCharacterError");
    }

    // TODO (bug 1401983): Move this API to TransceiverImpl so we don't need the
    // extra hops through RTCPeerConnection and PeerConnectionImpl
    this._pc._insertDTMF(this._transceiverImpl, tones, duration, interToneGap);
  }
}

setupPrototype(RTCRtpTransceiver, {
  classID: PC_TRANSCEIVER_CID,
  contractID: PC_TRANSCEIVER_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports])
});

class CreateOfferRequest {
  constructor(windowID, innerWindowID, callID, isSecure) {
    Object.assign(this, { windowID, innerWindowID, callID, isSecure });
  }
}
setupPrototype(CreateOfferRequest, {
  classID: PC_COREQUEST_CID,
  contractID: PC_COREQUEST_CONTRACT,
  QueryInterface: XPCOMUtils.generateQI([Ci.nsISupports])
});

this.NSGetFactory = XPCOMUtils.generateNSGetFactory(
  [GlobalPCList,
   RTCDTMFSender,
   RTCIceCandidate,
   RTCSessionDescription,
   RTCPeerConnection,
   RTCPeerConnectionStatic,
   RTCRtpReceiver,
   RTCRtpSender,
   RTCRtpTransceiver,
   RTCStatsReport,
   PeerConnectionObserver,
   CreateOfferRequest]
);
