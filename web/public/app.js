/**
 * CFAT Real-Time Engine Client
 * api.cfat.site / chat.cfat.site
 * Supports real-time room chat, targeted whispers, and binary file transfer.
 */

// Application State
const state = {
  room: "",
  username: "",
  clientId: "web-" + Math.random().toString(36).slice(2, 10) + Date.now().toString(36),
  usernameTaken: false,
  hasJoinedRoom: false,
  ws: null,
  wsUrl: "",
  participants: [],
  soundEnabled: localStorage.getItem("cfat_sound") !== "false",
  audioCtx: null,
  reconnectAttempts: 0,
  joined: false,
  outgoingTransfers: {}, // id -> transferObj
  incomingTransfers: {}, // id -> transferObj
  fileRegistry: {},      // id -> { id, filename, rawBytes, isIncoming }
  activeEditingTransferId: null,
  isCaptureArmed: false,
  captureStream: null,
  activeCameraDeviceId: "",
  availableCameras: [],
  remoteCaptureDevices: {}, // username -> boolean
  isViewfinderMinimized: false,
};

// DOM Elements
const elements = {
  lobbyScreen: document.getElementById("lobby-screen"),
  chatScreen: document.getElementById("chat-screen"),
  joinRoomInput: document.getElementById("join-room"),
  joinUserInput: document.getElementById("join-user"),
  activeRoomCode: document.getElementById("active-room-code"),
  statusDot: document.getElementById("status-dot"),
  statusText: document.getElementById("status-text"),
  participantCountBadge: document.getElementById("participant-count-badge"),
  drawerUserCount: document.getElementById("drawer-user-count"),
  participantsList: document.getElementById("participants-list"),
  participantsDrawer: document.getElementById("participants-drawer"),
  drawerBackdrop: document.getElementById("drawer-backdrop"),
  messagesStream: document.getElementById("messages-stream"),
  chatInput: document.getElementById("chat-input"),
  sendButton: document.getElementById("send-button"),
  attachButton: document.getElementById("attach-button"),
  fileInput: document.getElementById("file-input"),
  dropOverlay: document.getElementById("drop-overlay"),
  soundIconOn: document.getElementById("sound-icon-on"),
  soundIconOff: document.getElementById("sound-icon-off"),
  toastContainer: document.getElementById("toast-container"),
  fileEditorModal: document.getElementById("file-editor-modal"),
  fileEditorTextarea: document.getElementById("file-editor-textarea"),
  editorFilename: document.getElementById("editor-filename"),
  editorStatsInfo: document.getElementById("editor-stats-info"),
  captureTriggerBtn: document.getElementById("capture-trigger-btn"),
  makeCaptureBtn: document.getElementById("make-capture-btn"),
  captureViewfinder: document.getElementById("capture-viewfinder"),
  viewfinderVideo: document.getElementById("viewfinder-video"),
  viewfinderFlash: document.getElementById("viewfinder-flash"),
  viewfinderCameraSelect: document.getElementById("viewfinder-camera-select"),
  viewfinderDragHandle: document.getElementById("viewfinder-drag-handle"),
  viewfinderStatusText: document.getElementById("viewfinder-status-text"),
  vfMinIcon: document.getElementById("vf-min-icon"),
  imageLightboxModal: document.getElementById("image-lightbox-modal"),
  lightboxStage: document.getElementById("lightbox-stage"),
  lightboxImg: document.getElementById("lightbox-img"),
  lightboxCaption: document.getElementById("lightbox-caption"),
  lightboxResBadge: document.getElementById("lightbox-res-badge"),
  lightboxZoomLabel: document.getElementById("lightbox-zoom-label"),
  lightboxDownloadLink: document.getElementById("lightbox-download-link"),
};

// Architectural color palette for avatars
const AVATAR_PALETTE = [
  "#2563eb", // Cobalt
  "#0f766e", // Deep Teal
  "#b45309", // Amber
  "#334155", // Slate Gray
  "#047857", // Emerald
  "#be123c", // Crimson
  "#475569", // Cool Slate
  "#0369a1", // Steel Blue
];

// File Transfer Config
const WEB_FILE_SLICE = 16 * 1024; // 16 KB raw payload per chunk (safe under 32KB/64KB frame limits)
const WEB_CHUNK_PACE_MS = 25;      // 25ms pacing (~40 msgs/sec, fast and smooth under 800/5s limit)

// Initialization
document.addEventListener("DOMContentLoaded", async () => {
  updateSoundUI();
  initMobileViewport();
  initDragAndDrop();
  initViewfinderDrag();
  initLightboxZoom();

  const savedUser = localStorage.getItem("cfat_username") || "";
  if (savedUser) {
    elements.joinUserInput.value = savedUser;
  }

  const urlParams = new URLSearchParams(window.location.search);
  const roomParam = urlParams.get("room");
  if (roomParam) {
    elements.joinRoomInput.value = roomParam.toUpperCase().trim();
    elements.joinUserInput.focus();
  }

  // Fetch optional config from /api/config
  try {
    const res = await fetch("/api/config");
    if (res.ok) {
      const data = await res.json();
      if (data.wsUrl) {
        state.wsUrl = data.wsUrl;
      }
    }
  } catch (_) {
    // Falls back to current host
  }
});

function handleJoin(e) {
  e.preventDefault();
  const room = elements.joinRoomInput.value.trim().toUpperCase();
  const user = elements.joinUserInput.value.trim();
  if (!room || !user) return showToast("Enter a username and room");
  enterRoom(room, user);
}

// WEBSOCKET & ROOM LIFECYCLE
function enterRoom(room, user) {
  state.room = room;
  state.username = user;
  localStorage.setItem("cfat_username", user);

  elements.lobbyScreen.classList.remove("active");
  elements.chatScreen.classList.add("active");
  elements.activeRoomCode.textContent = room;
  elements.messagesStream.innerHTML = "";

  if (window.visualViewport) {
    elements.chatScreen.style.height = `${window.visualViewport.height}px`;
    elements.chatScreen.style.top = `${window.visualViewport.offsetTop}px`;
  }

  elements.chatInput.focus();

  const newUrl = `${window.location.pathname}?room=${encodeURIComponent(room)}`;
  window.history.replaceState({ room }, "", newUrl);

  connectWebSocket();
}

const MAX_FILE = 5 * 1024 * 1024;
const historyLines = document.getElementById("activity-lines");
const heartbeatLines = document.getElementById("heartbeat-lines");
let pingTimer, connectDeadline, retryTimer;
let lastPong = 0;
let lastPing = 0;
let pendingPeers = new Set();
const heartbeatStatus = document.getElementById("heartbeat-status");

function heartbeatEvent(kind, message) {
  const line = document.createElement("span");
  line.className = kind;
  line.textContent = new Date().toTimeString().slice(0, 8) + "  " + message + "\n";
  appendLogLine(heartbeatLines, line);
}

function logEvent(message, kind = "info") {
  const now = new Date();
  const line = document.createElement("span");
  line.className = kind;
  line.title = now.toLocaleString();
  const time = document.createElement("time");
  time.dateTime = now.toISOString();
  time.textContent = now.toTimeString().slice(0, 8) + "  ";
  line.append(time, message + "\n");
  appendLogLine(historyLines, line);
}

function appendLogLine(lines, line) {
  const follow = lines.scrollHeight - lines.scrollTop - lines.clientHeight < 32;
  lines.appendChild(line);
  while (lines.childNodes.length > 5000) lines.firstChild.remove();
  if (follow) lines.scrollTop = lines.scrollHeight;
}

const activityPanel = document.getElementById("activity");
const wideChat = matchMedia("(min-width: 960px)");
function layoutActivity() {
  activityPanel.close();
  activityPanel.open = wideChat.matches;
  historyLines.scrollTop = historyLines.scrollHeight;
  heartbeatLines.scrollTop = heartbeatLines.scrollHeight;
}
wideChat.addEventListener("change", layoutActivity);
layoutActivity();
activityPanel.addEventListener("toggle", () => {
  historyLines.scrollTop = historyLines.scrollHeight;
  heartbeatLines.scrollTop = heartbeatLines.scrollHeight;
});

function downloadActivity() {
  const activity = Array.from(historyLines.children, line =>
    line.firstChild.dateTime + "  " + line.lastChild.textContent).join("");
  const url = URL.createObjectURL(new Blob(["Activity log\n", activity,
    "\nHeartbeat\n", heartbeatLines.textContent], { type: "text/plain" }));
  triggerDownload(url, "chat-activity.txt");
  setTimeout(() => URL.revokeObjectURL(url), 10000);
}

setInterval(() => {
  if (!state.room) return;
  const age = lastPong ? Math.floor((Date.now() - lastPong) / 1000) + "s since pong" : "waiting for pong";
  const active = Object.values(state.outgoingTransfers).filter(t => !t.finished).length;
  const receiving = Object.values(state.incomingTransfers).filter(t => !t.finalized).length;
  heartbeatStatus.textContent = `${elements.statusText.textContent} · ${age} · ${state.ws?.bufferedAmount || 0} bytes queued · ${active} outgoing · ${receiving} incoming`;
}, 1000);

function retryConnection(reason) {
  clearTimeout(connectDeadline);
  clearInterval(pingTimer);
  clearTimeout(retryTimer);
  state.joined = false;
  lastPong = 0;
  if (state.ws) {
    state.ws.onclose = state.ws.onopen = state.ws.onmessage = state.ws.onerror = null;
    state.ws.close();
    state.ws = null;
  }
  if (!state.room || state.usernameTaken) return;
  const delay = Math.min(1000 * 2 ** state.reconnectAttempts++, 15000);
  heartbeatEvent("error", reason);
  logEvent(`${reason} · automatic retry #${state.reconnectAttempts} in ${delay / 1000}s`, "error");
  setStatus("connecting", "Reconnecting…");
  retryTimer = setTimeout(connectWebSocket, delay);
}

function connectWebSocket() {
  clearTimeout(retryTimer);
  clearInterval(pingTimer);
  clearTimeout(connectDeadline);
  state.joined = false;
  logEvent(`${state.hasJoinedRoom ? "Reconnecting" : "Connecting"} to room ${state.room} as ${state.username}`);
  setStatus("connecting", "Connecting...");

  // Cleanly close any pre-existing socket to prevent duplicate events
  if (state.ws) {
    state.ws.onopen = state.ws.onclose = null;
    state.ws.onerror = null;
    state.ws.onmessage = null;
    try { state.ws.close(); } catch (_) {}
    state.ws = null;
  }

  let targetWs = state.wsUrl;
  if (!targetWs) {
    if (window.location.hostname.includes("cfat.site")) {
      targetWs = "wss://api.cfat.site/ws";
    } else {
      const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
      targetWs = `${proto}//${window.location.host}/ws`;
    }
  }

  const endpoint = `${targetWs}?room=${encodeURIComponent(state.room)}&user=${encodeURIComponent(state.username)}&clientId=${encodeURIComponent(state.clientId)}&game=chat`;

  try {
    state.ws = new WebSocket(endpoint);
  } catch (err) {
    console.error("WebSocket failed:", err);
    retryConnection("Connection failed");
    return;
  }

  const socket = state.ws;
  connectDeadline = setTimeout(() => retryConnection("Room join timed out"), 15000);
  state.ws.onopen = () => {
    state.usernameTaken = false;
    logEvent("Socket open · waiting for room");
    let missed = 0;
    function heartbeat() {
      if (socket !== state.ws) return;
      if (lastPing > lastPong && ++missed >= 5) return retryConnection("Heartbeat timed out");
      if (lastPong >= lastPing) missed = 0;
      try {
        lastPing = Date.now();
        socket.send(JSON.stringify({ type: "ping" }));
        heartbeatEvent("sent", "↑ You → relay");
        if (state.joined) {
          for (const peer of pendingPeers) heartbeatEvent("pending", peer + " · no reply yet");
          pendingPeers = new Set(state.participants.filter(name => name !== state.username));
          if (pendingPeers.size) {
            socket.send(JSON.stringify({ type: "action", action: "peer_ping", id: lastPing, excludeSelf: true }));
            heartbeatEvent("sent", "↑ You → " + [...pendingPeers].join(", "));
          }
        }
      } catch {
        retryConnection("Ping failed");
      }
    }
    lastPing = lastPong = 0;
    pendingPeers.clear();
    pingTimer = setInterval(heartbeat, 3000);
    heartbeat();

    // Query active capture devices in the room, and announce if we are armed
    setTimeout(() => {
      if (socket === state.ws && socket.readyState === WebSocket.OPEN) {
        socket.send(JSON.stringify({ type: "action", action: "capture_query" }));
        if (state.isCaptureArmed) {
          broadcastCaptureStatus(true);
        }
      }
    }, 600);
  };

  state.ws.onmessage = (event) => {
    try {
      const data = JSON.parse(event.data);
      if (data.action === "file_request_chunks") {
        logEvent(`${data.fromUser || data.user} requested ${data.missing?.length || 0} missing chunks · ${state.outgoingTransfers[data.id]?.filename || data.id}`, "pending");
      }
      handleIncomingPacket(data);
    } catch (err) {
      logEvent("Packet error · " + err.message, "error");
    }
  };

  state.ws.onclose = (event) => {
    clearTimeout(connectDeadline);
    state.joined = false;
    if (pingTimer) {
      clearInterval(pingTimer);
      pingTimer = null;
    }

    if (event.code === 4004 || event.code === 4005) {
      leaveRoom();
      showToast(event.code === 4004 ? "Room full (2 people maximum)" : "Only one web client per room. Join with GLU.");
      elements.joinRoomInput.focus();
      return;
    }
    if (event.code === 4003 || state.usernameTaken) {
      state.reconnectAttempts = 0;
      setStatus("offline", "Handle Taken");
      elements.chatScreen.classList.remove("active");
      elements.lobbyScreen.classList.add("active");
      showToast(`Handle "${state.username}" is already in use in room ${state.room}. Please choose a different handle.`);
      elements.joinUserInput.focus();
      elements.joinUserInput.select();
      state.room = "";
      return;
    }

    retryConnection("Socket closed " + event.code + " " + event.reason);
  };

  state.ws.onerror = () => logEvent("WebSocket error", "error");
}

function handleIncomingPacket(packet) {
  switch (packet.type) {
    case "pong":
      lastPong = Date.now();
      state.reconnectAttempts = 0;
      heartbeatEvent("confirmed", "✓ Relay replied · " + (lastPong - lastPing) + " ms");
      break;
    case "room_state":
      clearTimeout(connectDeadline);
      updateParticipants(packet.users || []);
      if (!state.joined) {
        state.joined = true;
        setStatus("connected", "Connected");
        const rejoined = state.hasJoinedRoom;
        logEvent(`You ${rejoined ? "reconnected automatically to" : "joined"} room ${state.room} as ${state.username}`, "confirmed");
        logEvent("Online · " + state.participants.join(", "));
        if (rejoined) state.ws.send(JSON.stringify({ type: "action", action: "peer_reconnected", excludeSelf: true }));
        for (const t of Object.values(state.incomingTransfers)) {
          if (!t.finalized) requestMissingChunks(t);
        }
        for (const t of Object.values(state.outgoingTransfers)) {
          if (!t.finished) retryDelivery(t);
        }
      }
      if (!state.hasJoinedRoom || state.room !== packet.room) {
        renderSystemMessage(`Joined room ${packet.room}`);
        state.hasJoinedRoom = true;
      }
      break;

    case "user_joined":
      logEvent(`${packet.user} joined room ${state.room} · ${packet.users?.length ?? 0} online`, "confirmed");
      updateParticipants(packet.users || []);
      renderSystemMessage(`${packet.user} entered the room`);
      playChime("join");
      break;

    case "user_left":
      logEvent(`${packet.user} left room ${state.room} · ${packet.users?.length ?? 0} online`);
      pendingPeers.delete(packet.user);
      updateParticipants(packet.users || []);
      renderSystemMessage(`${packet.user} left the room`);
      cleanupUserFileTransfers(packet.user);
      break;

    case "error":
      logEvent("Server error · " + (packet.error || packet.message || packet.code), "error");
      if (packet.code === "USERNAME_TAKEN") {
        state.usernameTaken = true;
        showToast(packet.error || "Handle already taken in this room.");
        renderSystemMessage(`[Error] ${packet.error || "Handle already taken."}`);
      } else {
        showToast(packet.error || "An error occurred");
      }
      break;

    case "chat":
      renderChatMessage(packet.user, packet.message, packet.timestamp);
      if (packet.user !== state.username) {
        playChime("msg");
      }
      break;

    case "action":
    case "game":
      handleActionPacket(packet);
      break;
  }
}

// ACTION ROUTER (Whispers & File Sharing)
function handleActionPacket(packet) {
  const sender = packet.fromUser || packet.user;
  const action = packet.action;

  switch (action) {
    case "peer_reconnected":
      if (sender && sender !== state.username) logEvent(sender + " reconnected automatically", "confirmed");
      break;
    case "peer_ping":
      if (sender && sender !== state.username && Number.isSafeInteger(packet.id)) {
        heartbeatEvent("received", "↓ " + sender + " → you");
        state.ws.send(JSON.stringify({ type: "action", action: "peer_pong", id: packet.id, to: sender }));
      }
      break;
    case "peer_pong":
      if (packet.id === lastPing && pendingPeers.delete(sender)) {
        heartbeatEvent("received", "✓ " + sender + " replied · " + (Date.now() - lastPing) + " ms");
      }
      break;
    case "whisper":
      renderWhisperMessage(sender, state.username, packet.message, packet.timestamp || Date.now(), false);
      playChime("msg");
      break;

    case "file_receipt":
      recordDelivery(packet, sender);
      break;
    case "file_offer":
      handleIncomingFileOffer(packet);
      break;

    case "file_accept":
      handlePeerFileAccept(packet);
      break;

    case "file_reject":
      handlePeerFileReject(packet);
      break;

    case "file_chunk":
      handleIncomingFileChunk(packet);
      break;

    case "file_done":
      handleIncomingFileDone(packet);
      break;

    case "file_request_chunks":
      handlePeerFileRequestChunks(packet);
      break;

    case "file_cancel":
      handlePeerFileCancel(packet);
      break;

    case "capture_status":
      handlePeerCaptureStatus(sender, packet);
      break;

    case "capture_trigger":
      handleRemoteCaptureTrigger(packet);
      break;

    case "capture_query":
      if (state.isCaptureArmed) {
        broadcastCaptureStatus(true);
      }
      break;
  }
}

// MESSAGE RENDERING
function renderChatMessage(sender, text, timestamp) {
  const isSelf = sender === state.username;
  const timeStr = formatTime(timestamp);

  const row = document.createElement("div");
  row.className = `msg-row ${isSelf ? "self" : "peer"}`;

  const avatarColor = getAvatarColor(sender);
  const initial = sender.charAt(0).toUpperCase();

  row.innerHTML = `
    <div class="msg-avatar" style="background: ${avatarColor}">${initial}</div>
    <div class="msg-bubble-wrap">
      <div class="msg-meta">
        <span>${escapeHTML(sender)}</span>
        <span>·</span>
        <span>${timeStr}</span>
      </div>
      <div class="msg-bubble">${escapeHTML(text)}</div>
    </div>
  `;

  elements.messagesStream.appendChild(row);
  scrollToBottom();
}

function renderWhisperMessage(fromUser, toUser, message, timestamp, isSelf) {
  const timeStr = formatTime(timestamp);
  const row = document.createElement("div");
  row.className = `msg-row ${isSelf ? "self" : "peer"} whisper`;

  const avatarColor = getAvatarColor(fromUser);
  const initial = fromUser.charAt(0).toUpperCase();
  const label = isSelf ? `PM to ${escapeHTML(toUser)}` : `PM from ${escapeHTML(fromUser)}`;

  row.innerHTML = `
    <div class="msg-avatar" style="background: ${avatarColor}">${initial}</div>
    <div class="msg-bubble-wrap">
      <div class="msg-meta">
        <span class="whisper-badge">Whisper</span>
        <span>${label}</span>
        <span>·</span>
        <span>${timeStr}</span>
      </div>
      <div class="msg-bubble">${escapeHTML(message)}</div>
    </div>
  `;

  elements.messagesStream.appendChild(row);
  scrollToBottom();
}

function renderSystemMessage(text) {
  const div = document.createElement("div");
  div.className = "system-pill";
  div.textContent = text;
  elements.messagesStream.appendChild(div);
  scrollToBottom();
}

function handleSendMessage(e) {
  if (e) e.preventDefault();
  const text = elements.chatInput.value.trim();
  if (!text || !state.ws || state.ws.readyState !== WebSocket.OPEN) return;

  // Handle Whisper command: /w <user> <message>
  if (text.startsWith("/w ") || text.startsWith("/whisper ")) {
    const parts = text.split(" ");
    parts.shift();
    const to = parts.shift();
    const content = parts.join(" ").trim();
    if (!to || !content) {
      showToast("Usage: /w <user> <message>");
      return;
    }
    state.ws.send(JSON.stringify({
      type: "action",
      action: "whisper",
      to,
      message: content,
    }));
    renderWhisperMessage(state.username, to, content, Date.now(), true);
    elements.chatInput.value = "";
    elements.chatInput.focus();
    return;
  }

  state.ws.send(JSON.stringify({ type: "chat", text }));
  elements.chatInput.value = "";
  elements.chatInput.focus();
}

function handleInputKeydown(e) {
  if (e.key === "Enter" && !e.shiftKey) {
    e.preventDefault();
    handleSendMessage();
  }
}

function scrollToBottom() {
  elements.messagesStream.scrollTop = elements.messagesStream.scrollHeight;
}

// ============================================================
// FILE SHARING (SENDING & RECEIVING)
// ============================================================

function triggerFileInput() {
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
    return showToast("Connect to a room first");
  }
  elements.fileInput.value = "";
  elements.fileInput.click();
}

function handleFileSelected(e) {
  const file = e.target.files?.[0];
  if (!file) return;
  sendFile(file);
}

function initDragAndDrop() {
  const dropOverlay = elements.dropOverlay;
  const chatScreen = elements.chatScreen;

  let dragCounter = 0;

  window.addEventListener("dragenter", (e) => {
    if (!state.room || !chatScreen.classList.contains("active")) return;
    dragCounter++;
    if (dropOverlay) dropOverlay.classList.remove("hidden");
  });

  window.addEventListener("dragleave", (e) => {
    if (!state.room || !chatScreen.classList.contains("active")) return;
    dragCounter--;
    if (dragCounter <= 0 && dropOverlay) {
      dragCounter = 0;
      dropOverlay.classList.add("hidden");
    }
  });

  window.addEventListener("dragover", (e) => {
    e.preventDefault();
  });

  window.addEventListener("drop", (e) => {
    e.preventDefault();
    dragCounter = 0;
    if (dropOverlay) dropOverlay.classList.add("hidden");
    if (!state.room || !chatScreen.classList.contains("active")) return;

    const file = e.dataTransfer?.files?.[0];
    if (file) {
      sendFile(file);
    }
  });

  // Support pasting image/file from clipboard
  window.addEventListener("paste", (e) => {
    if (!state.room || !chatScreen.classList.contains("active")) return;
    const file = e.clipboardData?.files?.[0];
    if (file) {
      sendFile(file);
    }
  });
}

async function sendFile(file, originalSender) {
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
    return showToast("Not connected to room");
  }
  if (file.size > MAX_FILE) return showToast("File too large (5 MiB limit)");
  const socket = state.ws;
  if (!state.joined) return showToast("Waiting for room connection");

  showToast(`Preparing ${file.name}...`);
  const transferId = Array.from(crypto.getRandomValues(new Uint32Array(4)), n => n.toString(16).padStart(8, "0")).join("");
  const rawBuffer = await file.arrayBuffer();
  const rawBytes = new Uint8Array(rawBuffer);

  // Compress with deflate-raw if supported and smaller
  let payloadBytes = rawBytes;
  let isCompressed = false;
  try {
    const deflated = await compressDeflateRaw(rawBytes);
    if (deflated.length < rawBytes.length) {
      payloadBytes = deflated;
      isCompressed = true;
    }
  } catch (_) {}

  const totalChunks = Math.ceil(payloadBytes.length / WEB_FILE_SLICE);
  const sha256 = crypto.subtle && Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256", rawBytes)),
    b => b.toString(16).padStart(2, "0")).join("");
  if (socket !== state.ws || !state.joined) return showToast("Connection changed. Please resend.");
  const peers = state.participants.filter(u => u !== state.username);
  if (originalSender && !peers.includes(originalSender)) peers.push(originalSender);
  for (const old of Object.values(state.outgoingTransfers)) {
    if (old.filename === file.name && !old.finished) finishDelivery(old, "Superseded by newer edit");
  }

  const transfer = {
    id: transferId,
    filename: file.name,
    size: file.size,
    sha256,
    waiting: new Set(peers),
    attempts: 0,
    finished: false,
    payload: payloadBytes,
    compressed: isCompressed ? 1 : 0,
    totalChunks,
    acceptedBy: new Set(),
    isTransmitting: false,
    timer: null,
    cardEl: null,
  };
  state.outgoingTransfers[transferId] = transfer;

  state.fileRegistry[transferId] = {
    id: transferId,
    originalSender,
    filename: file.name,
    rawBytes: rawBytes,
    isIncoming: false,
  };

  transfer.cardEl = renderOutgoingFileCard(transfer);

  transfer.status = document.createElement("div");
  transfer.status.className = "delivery-status";
  transfer.cardEl.appendChild(transfer.status);
  if (!peers.length) return finishDelivery(transfer, "No recipients in room");
  retryDelivery(transfer);
}

function sendPart(ws, part) {
  if (ws !== state.ws || ws.readyState !== WebSocket.OPEN) return false;
  try {
    ws.send(JSON.stringify({ type: "action", ...part }));
    return true;
  } catch {
    retryConnection("File send interrupted");
    return false;
  }
}

function finishDelivery(t, label) {
  if (t.finished) return;
  t.finished = true;
  clearTimeout(t.retry);
  const raw = state.fileRegistry[t.id]?.rawBytes;
  updateOutgoingFileCardDone(t.cardEl, label, t.id, t.filename, isTextFile(t.filename, raw || t.payload));
  logEvent(t.filename + " · " + label, t.failed ? "error" : t.waiting.size ? "pending" : "info");
  scheduleTransferPruning(t.id);
}

function recordDelivery(packet, peer) {
  const t = state.outgoingTransfers[packet.id];
  if (!t || !t.waiting.has(peer)) return;
  const result = { target: "Saved to target", saved: "Saved separately", received: "Received in browser", failed: "Failed" }[packet.result];
  if (typeof result !== "string") return;
  t.waiting.delete(peer);
  if (packet.result === "failed") t.failed = true;
  const line = document.createElement("div");
  line.textContent = peer + " · " + result + (packet.reason ? " · " + packet.reason : "");
  t.status.appendChild(line);
  const detail = packet.result === "failed" ? "reported a transfer failure for" : "confirmed receipt of";
  logEvent(`${peer} ${detail} ${t.filename} · ${result}${packet.reason ? " · " + packet.reason : ""}`,
    packet.result === "failed" ? "error" : "confirmed");
  if (!t.waiting.size) finishDelivery(t, t.failed ? "Delivery failed for some recipients" : "Delivery confirmed");
}

function retryDelivery(t) {
  clearTimeout(t.retry);
  if (t.finished || !state.joined || state.outgoingTransfers[t.id] !== t) return;
  if (++t.attempts > 5) return finishDelivery(t, "Unconfirmed · " + [...t.waiting].join(", "));
  const { id, filename, size, compressed, totalChunks, sha256 } = t;
  const socket = state.ws;
  const attempt = t.attempts;
  const peers = [...t.waiting];
  if (!peers.some(peer => state.participants.includes(peer))) {
    const message = "Waiting for " + peers.join(", ") + " to reconnect";
    logEvent(t.filename + " · " + message);
    updateFileCardStatus(t.cardEl, message, 0);
    t.retry = setTimeout(() => retryDelivery(t), 8000);
    return;
  }
  const initial = attempt === 1;
  function transmit(part) {
    if (initial) return sendPart(socket, { ...part, excludeSelf: true });
    return peers.every(to => !t.waiting.has(to) || sendPart(socket, { ...part, to }));
  }
  if (!transmit({ action: "file_offer", id, filename, size, compressed, totalChunks, sha256 })) return;
  logEvent(`${initial ? "Sending" : "Retry #" + (attempt - 1)} · ${filename} (${humanSize(size)}) → ${peers.join(", ")}`, "sent");
  let index = 0;
  function tick() {
    if (socket !== state.ws || t.finished || attempt !== t.attempts || state.outgoingTransfers[id] !== t) return;
    if (socket.bufferedAmount > 256 * 1024) {
      t.retry = setTimeout(tick, 50);
      return;
    }
    if (index === totalChunks) {
      if (!transmit({ action: "file_done", id, totalChunks })) return;
      logEvent(`Sent ${filename} · awaiting confirmation from ${[...t.waiting].join(", ")}`, "pending");
      updateFileCardStatus(t.cardEl, "Awaiting confirmation · " + [...t.waiting].join(", "), 100);
      t.retry = setTimeout(() => retryDelivery(t), 8000);
      return;
    }
    const start = index * WEB_FILE_SLICE;
    const d = uint8ToBase64(t.payload.subarray(start, start + WEB_FILE_SLICE));
    if (!transmit({ action: "file_chunk", id, index, i: index, n: totalChunks, d })) return;
    index++;
    if (index % 32 === 0 && index < totalChunks) {
      logEvent(`Sending ${filename} · ${index}/${totalChunks} chunks`);
    }
    updateFileCardStatus(t.cardEl, "Sending · attempt " + attempt, Math.round(index * 100 / totalChunks));
    t.retry = setTimeout(tick, WEB_CHUNK_PACE_MS);
  }
  // WebSocket preserves offer/chunk order. Give a retry time to return a cached receipt.
  t.retry = setTimeout(tick, initial ? 0 : 300);
}

function handlePeerFileAccept(packet) {
  const transfer = state.outgoingTransfers[packet.id];
  const peer = packet.fromUser || packet.user;
  if (transfer && transfer.waiting.has(peer)) {
    transfer.acceptedBy.add(peer);
    logEvent(`${peer} accepted ${transfer.filename} · awaiting receipt`);
  }
}

function handlePeerFileReject(packet) {
  // Selective rejection from a single user does not cancel room broadcast
  const transfer = state.outgoingTransfers[packet.id];
  if (!transfer) return;
  const peer = packet.fromUser || packet.user;
  if (peer) {
    transfer.acceptedBy.delete(peer);
    recordDelivery({ id: packet.id, result: "failed", reason: "Declined by recipient" }, peer);
  }
}

function handlePeerFileRequestChunks(packet) {
  const transfer = state.outgoingTransfers[packet.id] || (state.recentOutgoingTransfers && state.recentOutgoingTransfers[packet.id]);
  if (!transfer) return;
  const peer = packet.fromUser || packet.user;
  if (!peer || !Array.isArray(packet.missing)) return;

  const payload = transfer.payload;
  const totalChunks = transfer.totalChunks;
  const missingList = packet.missing.filter((idx) => Number.isInteger(idx) && idx >= 0 && idx < totalChunks);
  let mIdx = 0;

  const socket = state.ws;
  function sendNextRetryChunk() {
    if (state.ws !== socket || transfer.finished || !transfer.waiting.has(peer)) return;
    if (mIdx >= missingList.length) {
      sendPart(socket, { action: "file_done", to: peer, id: transfer.id, totalChunks });
      return;
    }
    const idx = missingList[mIdx++];
    const start = idx * WEB_FILE_SLICE;
    const slice = payload.subarray(start, start + WEB_FILE_SLICE);
    const b64 = uint8ToBase64(slice);

    if (!sendPart(socket, {
      action: "file_chunk",
      to: peer,
      id: transfer.id,
      i: idx,
      index: idx,
      n: totalChunks,
      totalChunks,
      d: b64,
    })) return;
    setTimeout(sendNextRetryChunk, 15);
  }
  sendNextRetryChunk();
}

function scheduleTransferPruning(id) {
  if (!state.recentOutgoingTransfers) state.recentOutgoingTransfers = {};
  if (state.outgoingTransfers[id]) {
    state.recentOutgoingTransfers[id] = state.outgoingTransfers[id];
  }
  setTimeout(() => {
    delete state.outgoingTransfers[id];
    if (state.recentOutgoingTransfers) delete state.recentOutgoingTransfers[id];
  }, 120_000); // Keep in memory for 2 minutes for chunk recovery requests
}

function handleIncomingFileOffer(packet) {
  const sender = packet.fromUser || packet.user;
  if (!sender || sender.toLowerCase() === state.username.toLowerCase()) return;

  const id = packet.id;
  const filename = String(packet.filename || "file").replace(/[/\\]/g, "_");
  const size = Number(packet.size) || 0;
  const compressed = Boolean(packet.compressed);
  const totalChunks = Number(packet.totalChunks) || 0;

  if (!/^[a-zA-Z0-9_-]{1,80}$/.test(id)) return;
  if (!Number.isSafeInteger(size) || size < 0 || size > MAX_FILE ||
      !Number.isInteger(totalChunks) || totalChunks < 0 || totalChunks > 320 || (!totalChunks && size)) {
    logEvent(`Rejected ${filename} from ${sender} · invalid size or over 5 MiB`, "error");
    sendPart(state.ws, { action: "file_receipt", id, to: sender, result: "failed", reason: "Invalid size or over 5 MiB" });
    return;
  }
  const prior = state.incomingTransfers[id];
  if (prior) {
    if (prior.from === sender && prior.receipt) sendPart(state.ws, prior.receipt);
    return;
  }

  const transfer = {
    id,
    from: sender,
    sha256: packet.sha256,
    bytes: 0,
    filename,
    size,
    compressed,
    totalChunks,
    chunks: new Array(Math.max(1, totalChunks)).fill(null),
    receivedChunks: 0,
    cardEl: null,
    finalized: false,
    watchdogTimer: null,
    retryCount: 0,
  };
  state.incomingTransfers[id] = transfer;
  logEvent(`${sender} is sending ${filename} · ${humanSize(size)} · ${totalChunks} chunks`, "received");

  transfer.cardEl = renderIncomingFileCard(transfer);
  playChime("msg");

  updateFileCardReceiving(transfer.cardEl, `Receiving from ${sender}...`);

  // Auto-send accept confirmation back to sender
  if (state.ws && state.ws.readyState === WebSocket.OPEN) {
    state.ws.send(JSON.stringify({
      type: "action",
      action: "file_accept",
      to: sender,
      id: transfer.id,
    }));
  }

  if (size === 0 && totalChunks === 0) {
    finalizeIncomingFile(transfer);
    return;
  }

  resetIncomingWatchdog(transfer);
}

window.acceptIncomingFile = function(id) {
  const t = state.incomingTransfers[id];
  if (!t) return;
  updateFileCardReceiving(t.cardEl, `Receiving from ${t.from}...`);
  if (state.ws && state.ws.readyState === WebSocket.OPEN) {
    state.ws.send(JSON.stringify({
      type: "action",
      action: "file_accept",
      to: t.from,
      id: t.id,
    }));
  }
};

window.rejectIncomingFile = function(id) {
  const t = state.incomingTransfers[id];
  if (!t) return;
  updateFileCardDone(t.cardEl, "Transfer declined");
  if (state.ws && state.ws.readyState === WebSocket.OPEN) {
    state.ws.send(JSON.stringify({
      type: "action",
      action: "file_reject",
      to: t.from,
      id: t.id,
    }));
  }
  delete state.incomingTransfers[id];
};

function handleIncomingFileChunk(packet) {
  const t = state.incomingTransfers[packet.id];
  const sender = packet.fromUser || packet.user;
  if (!t || t.finalized) return;
  if (sender && t.from.toLowerCase() !== sender.toLowerCase()) return;

  const idx = Number(packet.index !== undefined ? packet.index : packet.i);
  const total = Number(packet.totalChunks !== undefined ? packet.totalChunks : packet.n);
  const b64 = String(packet.data !== undefined ? packet.data : (packet.d || ""));

  if (!Number.isInteger(idx) || idx < 0 || idx >= t.totalChunks || !b64) return;
  if (t.chunks[idx] !== null) return; // duplicate chunk

  const chunkBuf = base64ToUint8(b64);
  t.bytes += chunkBuf.length;
  if (t.bytes > MAX_FILE) return failIncoming(t, "File exceeds 5 MiB");
  t.retryCount = 0;
  t.chunks[idx] = chunkBuf;
  t.receivedChunks++;
  if (t.receivedChunks % 32 === 0 && t.receivedChunks < t.totalChunks) {
    logEvent(`Receiving ${t.filename} from ${t.from} · ${t.receivedChunks}/${t.totalChunks} chunks`);
  }

  const pct = Math.round((t.receivedChunks / t.totalChunks) * 100);
  const approxBytes = Math.min(t.size, Math.round((t.receivedChunks / t.totalChunks) * t.size));
  updateFileCardStatus(t.cardEl, `Receiving (${humanSize(approxBytes)} / ${humanSize(t.size)})...`, pct);

  resetIncomingWatchdog(t);

  if (t.receivedChunks >= t.totalChunks) {
    finalizeIncomingFile(t);
  }
}

function handleIncomingFileDone(packet) {
  const t = state.incomingTransfers[packet.id];
  if (!t || t.finalized) return;

  if (t.receivedChunks >= t.totalChunks) {
    finalizeIncomingFile(t);
  } else {
    requestMissingChunks(t);
  }
}

function resetIncomingWatchdog(t) {
  if (t.watchdogTimer) clearTimeout(t.watchdogTimer);
  if (t.finalized) return;

  t.watchdogTimer = setTimeout(() => {
    if (!t.finalized && t.receivedChunks < t.totalChunks) {
      requestMissingChunks(t);
    }
  }, 2500);
}

function requestMissingChunks(t) {
  if (!t || t.finalized || !state.ws || state.ws.readyState !== WebSocket.OPEN) return;
  t.retryCount = (t.retryCount || 0) + 1;
  if (t.retryCount > 5) {
    if (t.watchdogTimer) clearTimeout(t.watchdogTimer);
    failIncoming(t, "Missing chunks");
    return;
  }

  const missing = [];
  for (let i = 0; i < t.totalChunks; i++) {
    if (t.chunks[i] === null) missing.push(i);
  }

  if (missing.length === 0) {
    finalizeIncomingFile(t);
    return;
  }

  logEvent(`Requesting ${missing.length} missing chunks of ${t.filename} from ${t.from} · retry #${t.retryCount}`, "pending");
  updateFileCardStatus(
    t.cardEl,
    `Recovering ${missing.length} missing parts (retry ${t.retryCount})...`,
    Math.round((t.receivedChunks / t.totalChunks) * 100)
  );

  state.ws.send(JSON.stringify({
    type: "action",
    action: "file_request_chunks",
    to: t.from,
    id: t.id,
    missing: missing.slice(0, 50),
  }));

  resetIncomingWatchdog(t);
}

function handlePeerFileCancel(packet) {
  const id = packet.id;
  const t = state.incomingTransfers[id];
  if (t) {
    clearTimeout(t.watchdogTimer);
    logEvent(`${t.from} cancelled ${t.filename}`, "pending");
    updateFileCardDone(t.cardEl, "Transfer cancelled by sender");
    delete state.incomingTransfers[id];
  }
}

function incomingReceipt(t, result, reason) {
  clearTimeout(t.watchdogTimer);
  t.chunks = [];
  t.receipt = { action: "file_receipt", to: t.from, id: t.id, result, reason };
  if (state.incomingTransfers[t.id] === t && state.ws) sendPart(state.ws, t.receipt);
}

function failIncoming(t, reason) {
  logEvent(`Could not receive ${t.filename} from ${t.from} · ${reason}`, "error");
  t.finalized = true;
  updateFileCardDone(t.cardEl, reason);
  incomingReceipt(t, "failed", reason);
}

async function finalizeIncomingFile(t) {
  if (t.finalized) return;
  t.finalized = true;

  updateFileCardStatus(t.cardEl, "Assembling & decompressing...", 100);

  let combined;
  if (t.totalChunks > 0) {
    const totalBytes = t.chunks.reduce((acc, c) => acc + (c ? c.length : 0), 0);
    combined = new Uint8Array(totalBytes);
    let offset = 0;
    for (const c of t.chunks) {
      if (c) {
        combined.set(c, offset);
        offset += c.length;
      }
    }
  } else {
    combined = new Uint8Array(0);
  }

  let finalBytes = combined;
  if (t.compressed && combined.length > 0) {
    try {
      finalBytes = await decompressDeflateRaw(combined);
    } catch (err) {
      return failIncoming(t, "Decompression failed");
    }
  }

  if (finalBytes.length !== t.size) return failIncoming(t, "Incomplete file");
  if (t.sha256 && crypto.subtle) {
    const digest = await crypto.subtle.digest("SHA-256", finalBytes);
    const hex = Array.from(new Uint8Array(digest), b => b.toString(16).padStart(2, "0")).join("");
    if (hex !== t.sha256) return failIncoming(t, "Checksum mismatch");
  }
  if (state.incomingTransfers[t.id] !== t) return;
  const blob = new Blob([finalBytes]);
  const blobUrl = URL.createObjectURL(blob);
  t.downloadUrl = blobUrl;
  t.rawBytes = finalBytes;

  state.fileRegistry[t.id] = {
    id: t.id,
    originalSender: t.from,
    filename: t.filename,
    rawBytes: finalBytes,
    isIncoming: true,
  };

  const isText = isTextFile(t.filename, finalBytes);

  updateFileCardReady(t.cardEl, t.filename, humanSize(finalBytes.length), blobUrl, t.id, isText);
  playChime("msg");
  logEvent(`You received ${t.filename} from ${t.from} · ${humanSize(finalBytes.length)}`, "confirmed");
  incomingReceipt(t, "received");
  showToast(`File ready: ${t.filename}`);
}

function cleanupUserFileTransfers(peerName) {
  for (const [id, t] of Object.entries(state.incomingTransfers)) {
    if (t.from === peerName && !t.finalized) {
      clearTimeout(t.watchdogTimer);
      logEvent(`Interrupted · ${t.filename} from ${peerName} · ${t.receivedChunks}/${t.totalChunks} chunks`, "pending");
      updateFileCardDone(t.cardEl, `${peerName} disconnected`);
      delete state.incomingTransfers[id];
    }
  }
  for (const [id, t] of Object.entries(state.outgoingTransfers)) {
    if (t.acceptedBy && typeof t.acceptedBy.delete === "function") {
      t.acceptedBy.delete(peerName);
    }
  }
}

// FILE CARD UI RENDERERS
function renderOutgoingFileCard(transfer) {
  const timeStr = formatTime(Date.now());
  const row = document.createElement("div");
  row.className = "msg-row self";

  const avatarColor = getAvatarColor(state.username);
  const initial = state.username.charAt(0).toUpperCase();

  row.innerHTML = `
    <div class="msg-avatar" style="background: ${avatarColor}">${initial}</div>
    <div class="msg-bubble-wrap">
      <div class="msg-meta">
        <span>${escapeHTML(state.username)}</span>
        <span>·</span>
        <span>${timeStr}</span>
      </div>
      <div class="file-card" id="file-${transfer.id}">
        <div class="file-card-main">
          <div class="file-card-icon">
            <svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"></path><polyline points="14 2 14 8 20 8"></polyline><line x1="16" y1="13" x2="8" y2="13"></line><line x1="16" y1="17" x2="8" y2="17"></line><polyline points="10 9 9 9 8 9"></polyline></svg>
          </div>
          <div class="file-card-details">
            <div class="file-card-name" title="${escapeHTML(transfer.filename)}">${escapeHTML(transfer.filename)}</div>
            <div class="file-card-size">${humanSize(transfer.size)}</div>
          </div>
        </div>
        <div class="file-progress-track">
          <div class="file-progress-fill" style="width: 0%;"></div>
        </div>
        <div class="file-card-status">
          <span>Offered to room · Waiting for peer...</span>
          <span class="pct-text">0%</span>
        </div>
      </div>
    </div>
  `;

  elements.messagesStream.appendChild(row);
  scrollToBottom();
  return row.querySelector(`#file-${transfer.id}`);
}

function renderIncomingFileCard(transfer) {
  const timeStr = formatTime(Date.now());
  const row = document.createElement("div");
  row.className = "msg-row peer";

  const avatarColor = getAvatarColor(transfer.from);
  const initial = transfer.from.charAt(0).toUpperCase();

  row.innerHTML = `
    <div class="msg-avatar" style="background: ${avatarColor}">${initial}</div>
    <div class="msg-bubble-wrap">
      <div class="msg-meta">
        <span>${escapeHTML(transfer.from)}</span>
        <span>·</span>
        <span>${timeStr}</span>
      </div>
      <div class="file-card" id="file-${transfer.id}">
        <div class="file-card-main">
          <div class="file-card-icon">
            <svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"></path><polyline points="14 2 14 8 20 8"></polyline><line x1="16" y1="13" x2="8" y2="13"></line><line x1="16" y1="17" x2="8" y2="17"></line><polyline points="10 9 9 9 8 9"></polyline></svg>
          </div>
          <div class="file-card-details">
            <div class="file-card-name" title="${escapeHTML(transfer.filename)}">${escapeHTML(transfer.filename)}</div>
            <div class="file-card-size">${humanSize(transfer.size)}</div>
          </div>
        </div>
        <div class="file-progress-track hidden">
          <div class="file-progress-fill" style="width: 0%;"></div>
        </div>
        <div class="file-card-status">
          <span>${escapeHTML(transfer.from)} wants to send this file.</span>
          <span class="pct-text"></span>
        </div>
        <div class="file-card-actions">
          <button type="button" class="btn-file primary" onclick="acceptIncomingFile('${transfer.id}')">
            <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><polyline points="20 6 9 17 4 12"></polyline></svg>
            <span>Accept</span>
          </button>
          <button type="button" class="btn-file secondary" onclick="rejectIncomingFile('${transfer.id}')">
            <span>Decline</span>
          </button>
        </div>
      </div>
    </div>
  `;

  elements.messagesStream.appendChild(row);
  scrollToBottom();
  return row.querySelector(`#file-${transfer.id}`);
}

function updateFileCardStatus(cardEl, text, pct) {
  if (!cardEl) return;
  const statusSpan = cardEl.querySelector(".file-card-status span:first-child");
  const pctSpan = cardEl.querySelector(".pct-text");
  const fill = cardEl.querySelector(".file-progress-fill");
  const track = cardEl.querySelector(".file-progress-track");

  if (track) track.classList.remove("hidden");
  if (statusSpan) statusSpan.textContent = text;
  if (pctSpan && typeof pct === "number") pctSpan.textContent = `${pct}%`;
  if (fill && typeof pct === "number") fill.style.width = `${pct}%`;
}

function updateFileCardReceiving(cardEl, text) {
  if (!cardEl) return;
  const actions = cardEl.querySelector(".file-card-actions");
  if (actions) actions.remove();
  const track = cardEl.querySelector(".file-progress-track");
  if (track) track.classList.remove("hidden");
  const statusSpan = cardEl.querySelector(".file-card-status span:first-child");
  if (statusSpan) statusSpan.textContent = text;
}

function updateFileCardDone(cardEl, text) {
  if (!cardEl) return;
  const actions = cardEl.querySelector(".file-card-actions");
  if (actions) actions.remove();
  const track = cardEl.querySelector(".file-progress-track");
  if (track) track.classList.add("hidden");
  const statusSpan = cardEl.querySelector(".file-card-status span:first-child");
  if (statusSpan) statusSpan.textContent = text;
  const pctSpan = cardEl.querySelector(".pct-text");
  if (pctSpan) pctSpan.textContent = "";
}

function convertImageUrlToPngBlob(url) {
  return new Promise((resolve, reject) => {
    const img = new Image();
    img.onload = () => {
      const canvas = document.createElement("canvas");
      canvas.width = img.naturalWidth || img.width;
      canvas.height = img.naturalHeight || img.height;
      const ctx = canvas.getContext("2d");
      ctx.drawImage(img, 0, 0);
      canvas.toBlob((blob) => {
        if (blob) resolve(blob);
        else reject(new Error("PNG conversion failed"));
      }, "image/png");
    };
    img.onerror = () => reject(new Error("Failed to load image for clipboard"));
    img.src = url;
  });
}

async function copyImageToClipboard(url, btnEl) {
  if (!url) return;
  if (!navigator.clipboard || typeof ClipboardItem === "undefined") {
    showToast("Clipboard image copy is not supported in this browser");
    return;
  }

  const markCopied = () => {
    showToast("Image copied to clipboard");
    if (btnEl) {
      btnEl.classList.add("copied");
      setTimeout(() => btnEl.classList.remove("copied"), 1500);
    }
  };

  try {
    // Passing a Promise<Blob> preserves user-gesture context in Safari/WebKit
    const pngPromise = convertImageUrlToPngBlob(url);
    await navigator.clipboard.write([new ClipboardItem({ "image/png": pngPromise })]);
    markCopied();
  } catch (_) {
    try {
      const pngBlob = await convertImageUrlToPngBlob(url);
      await navigator.clipboard.write([new ClipboardItem({ "image/png": pngBlob })]);
      markCopied();
    } catch (err) {
      console.error("Copy image failed:", err);
      showToast("Could not copy image to clipboard");
    }
  }
}

function attachImageCardUI(cardEl, url, filename) {
  if (!cardEl || !url) return;

  let previewEl = cardEl.querySelector(".file-card-preview");
  if (!previewEl) {
    previewEl = document.createElement("div");
    previewEl.className = "file-card-preview";
    previewEl.onclick = () => openImageLightbox(url, filename);
    previewEl.innerHTML = `
      <img src="${url}" class="file-card-img" alt="${escapeHTML(filename)}" loading="lazy">
      <div class="preview-overlay">
        <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2"><circle cx="11" cy="11" r="8"></circle><line x1="21" y1="21" x2="16.65" y2="16.65"></line><line x1="11" y1="8" x2="11" y2="14"></line><line x1="8" y1="11" x2="14" y2="11"></line></svg>
        <span>Open Full Res</span>
      </div>
    `;
    const mainEl = cardEl.querySelector(".file-card-main");
    if (mainEl && mainEl.nextSibling) {
      cardEl.insertBefore(previewEl, mainEl.nextSibling);
    } else {
      cardEl.appendChild(previewEl);
    }
  }

  let actions = cardEl.querySelector(".file-card-actions");
  if (!actions) {
    actions = document.createElement("div");
    actions.className = "file-card-actions";
    cardEl.appendChild(actions);
  }

  actions.innerHTML = `
    <button type="button" class="btn-file open-img" data-action="open">
      <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M15 3h6v6"></path><path d="M9 21H3v-6"></path><path d="M21 3l-7 7"></path><path d="M3 21l7-7"></path></svg>
      <span>Open</span>
    </button>
    <button type="button" class="btn-file icon-only copy-img" data-action="copy" title="Copy image to clipboard" aria-label="Copy image to clipboard">
      <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><rect x="9" y="9" width="13" height="13" rx="2" ry="2"></rect><path d="M5 15H4a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2h9a2 2 0 0 1 2 2v1"></path></svg>
    </button>
    <a class="btn-file icon-only download" href="${url}" download="${escapeHTML(filename)}" title="Download image" aria-label="Download image">
      <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"></path><polyline points="7 10 12 15 17 10"></polyline><line x1="12" y1="15" x2="12" y2="3"></line></svg>
    </a>
  `;

  const openBtn = actions.querySelector('[data-action="open"]');
  if (openBtn) openBtn.onclick = () => openImageLightbox(url, filename);

  const copyBtn = actions.querySelector('[data-action="copy"]');
  if (copyBtn) copyBtn.onclick = () => copyImageToClipboard(url, copyBtn);
}

function updateFileCardReady(cardEl, filename, sizeStr, downloadUrl, transferId, isText) {
  if (!cardEl) return;
  const track = cardEl.querySelector(".file-progress-track");
  if (track) track.classList.add("hidden");
  const statusSpan = cardEl.querySelector(".file-card-status span:first-child");
  if (statusSpan) statusSpan.textContent = `Ready (${sizeStr})`;
  const pctSpan = cardEl.querySelector(".pct-text");
  if (pctSpan) pctSpan.textContent = "";

  // Inline Image Preview + 3 actions (Open, Copy, Download) for image files
  if (isImageFile(filename) && downloadUrl) {
    attachImageCardUI(cardEl, downloadUrl, filename);
    return;
  }

  const actions = cardEl.querySelector(".file-card-actions") || document.createElement("div");
  actions.className = "file-card-actions";
  
  let buttonsHtml = `
    <a class="btn-file download" href="${downloadUrl}" download="${escapeHTML(filename)}">
      <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"></path><polyline points="7 10 12 15 17 10"></polyline><line x1="12" y1="15" x2="12" y2="3"></line></svg>
      <span>Download</span>
    </a>
  `;

  if (isText && transferId) {
    buttonsHtml += `
      <button type="button" class="btn-file edit" onclick="openFileEditor('${escapeHTML(transferId)}')">
        <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H4a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h14a2 2 0 0 0 2-2v-7"></path><path d="M18.5 2.5a2.121 2.121 0 0 1 3 3L12 15l-4 1 1-4 9.5-9.5z"></path></svg>
        <span>Edit & Resend</span>
      </button>
    `;
  }

  actions.innerHTML = buttonsHtml;
  if (!cardEl.querySelector(".file-card-actions")) {
    cardEl.appendChild(actions);
  }
}

function updateOutgoingFileCardDone(cardEl, text, transferId, filename, isText) {
  updateFileCardDone(cardEl, text);

  // Render outgoing image preview + 3 actions (Open, Copy, Download)
  if (isImageFile(filename) && transferId && cardEl) {
    const regItem = state.fileRegistry[transferId] || state.outgoingTransfers[transferId];
    if (regItem) {
      let blobUrl = regItem.blobUrl || regItem.downloadUrl;
      if (!blobUrl && (regItem.rawBytes || regItem.payload)) {
        try {
          blobUrl = URL.createObjectURL(new Blob([regItem.rawBytes || regItem.payload]));
          regItem.blobUrl = blobUrl;
        } catch (_) {}
      }
      if (blobUrl) {
        attachImageCardUI(cardEl, blobUrl, filename);
      }
    }
  }

  if (isText && transferId && cardEl) {
    let actions = cardEl.querySelector(".file-card-actions");
    if (!actions) {
      actions = document.createElement("div");
      actions.className = "file-card-actions";
      cardEl.appendChild(actions);
    }
    actions.innerHTML = `
      <button type="button" class="btn-file edit" onclick="openFileEditor('${escapeHTML(transferId)}')">
        <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4H4a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h14a2 2 0 0 0 2-2v-7"></path><path d="M18.5 2.5a2.121 2.121 0 0 1 3 3L12 15l-4 1 1-4 9.5-9.5z"></path></svg>
        <span>Edit & Resend</span>
      </button>
    `;
  }
}

// ============================================================
// BASE64 & DEFLATE-RAW STREAM UTILITIES
// ============================================================

function uint8ToBase64(bytes) {
  let binary = "";
  const len = bytes.byteLength;
  const chunkSize = 0x8000;
  for (let i = 0; i < len; i += chunkSize) {
    const chunk = bytes.subarray(i, Math.min(i + chunkSize, len));
    binary += String.fromCharCode.apply(null, chunk);
  }
  return btoa(binary);
}

function base64ToUint8(base64) {
  const binary = atob(base64);
  const len = binary.length;
  const bytes = new Uint8Array(len);
  for (let i = 0; i < len; i++) {
    bytes[i] = binary.charCodeAt(i);
  }
  return bytes;
}

async function compressDeflateRaw(uint8Array) {
  if (typeof CompressionStream === "undefined") return uint8Array;
  const cs = new CompressionStream("deflate-raw");
  const writer = cs.writable.getWriter();
  writer.write(uint8Array);
  writer.close();
  const chunks = [];
  const reader = cs.readable.getReader();
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
  }
  const total = chunks.reduce((acc, c) => acc + c.length, 0);
  const res = new Uint8Array(total);
  let offset = 0;
  for (const c of chunks) {
    res.set(c, offset);
    offset += c.length;
  }
  return res;
}

async function decompressDeflateRaw(uint8Array) {
  const stream = new Blob([uint8Array]).stream().pipeThrough(new DecompressionStream("deflate-raw"));
  const reader = stream.getReader();
  const chunks = [];
  let length = 0;
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    length += value.length;
    if (length > MAX_FILE) {
      await reader.cancel();
      throw Error("File exceeds 5 MiB");
    }
    chunks.push(value);
  }
  const total = chunks.reduce((acc, c) => acc + c.length, 0);
  const res = new Uint8Array(total);
  let offset = 0;
  for (const c of chunks) {
    res.set(c, offset);
    offset += c.length;
  }
  return res;
}

function humanSize(bytes) {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1048576) return `${(bytes / 1024).toFixed(1)} KB`;
  return `${(bytes / 1048576).toFixed(1)} MB`;
}

function triggerDownload(url, filename) {
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  a.remove();
}

// PARTICIPANTS
function updateParticipants(users) {
  state.participants = users;
  elements.participantCountBadge.textContent = users.length;
  elements.drawerUserCount.textContent = users.length;

  elements.participantsList.innerHTML = users
    .map((u) => {
      const isSelf = u === state.username;
      const initial = u.charAt(0).toUpperCase();
      const color = getAvatarColor(u);
      return `
        <li class="member-item">
          <div class="msg-avatar" style="background: ${color}">${initial}</div>
          <div class="member-meta">
            <span>${escapeHTML(u)}</span>
            ${isSelf ? '<span class="you-tag">You</span>' : ""}
          </div>
        </li>
      `;
    })
    .join("");
}

function toggleParticipantsDrawer() {
  const isHidden = elements.participantsDrawer.classList.contains("hidden");
  if (isHidden) {
    elements.participantsDrawer.classList.remove("hidden");
    elements.drawerBackdrop.classList.remove("hidden");
  } else {
    elements.participantsDrawer.classList.add("hidden");
    elements.drawerBackdrop.classList.add("hidden");
  }
}

// STATUS & UTILS
function setStatus(type, label) {
  let indicatorCls = "status-indicator";
  if (type === "connected") indicatorCls += " live";
  else if (type === "connecting") indicatorCls += " pending";
  elements.statusDot.className = indicatorCls;
  elements.statusText.textContent = label;
}

function leaveRoom() {
  logEvent("You left room " + state.room);
  if (state.isCaptureArmed) {
    stopCaptureDevice();
  }
  state.remoteCaptureDevices = {};
  updateCaptureTriggerButtonVisibility();

  clearTimeout(connectDeadline);
  clearTimeout(retryTimer);
  for (const t of Object.values(state.incomingTransfers)) clearTimeout(t.watchdogTimer);
  for (const t of Object.values(state.outgoingTransfers)) clearTimeout(t.retry);
  state.incomingTransfers = {};
  state.outgoingTransfers = {};
  state.recentOutgoingTransfers = {};
  state.fileRegistry = {};
  state.participants = [];
  state.joined = false;
  state.room = "";
  state.hasJoinedRoom = false;
  state.usernameTaken = false;
  state.reconnectAttempts = 0;

  if (pingTimer) {
    clearInterval(pingTimer);
    pingTimer = null;
  }

  if (state.ws) {
    state.ws.onclose = null;
    try { state.ws.close(); } catch (_) {}
    state.ws = null;
  }

  if (elements.chatScreen) {
    elements.chatScreen.style.height = "";
    elements.chatScreen.style.top = "";
  }

  window.history.replaceState({}, "", window.location.pathname);
  elements.chatScreen.classList.remove("active");
  elements.lobbyScreen.classList.add("active");
}

function initMobileViewport() {
  if (!window.visualViewport) return;

  const handleViewportChange = () => {
    if (!elements.chatScreen || !elements.chatScreen.classList.contains("active")) return;

    const vv = window.visualViewport;
    elements.chatScreen.style.height = `${vv.height}px`;
    elements.chatScreen.style.top = `${vv.offsetTop}px`;

    if (window.scrollY !== 0 || window.scrollX !== 0) {
      window.scrollTo(0, 0);
    }

    scrollToBottom();
  };

  window.visualViewport.addEventListener("resize", handleViewportChange);
  window.visualViewport.addEventListener("scroll", () => {
    if (window.scrollY !== 0 || window.scrollX !== 0) {
      window.scrollTo(0, 0);
    }
  });

  elements.chatInput.addEventListener("focus", () => {
    setTimeout(handleViewportChange, 120);
  });
}

function copyInviteLink() {
  const url = `${window.location.origin}${window.location.pathname}?room=${encodeURIComponent(state.room)}`;
  navigator.clipboard.writeText(url).then(() => {
    showToast("Invite link copied");
  }).catch(() => {
    prompt("Copy link:", url);
  });
}

function showToast(msg) {
  const toast = document.createElement("div");
  toast.className = "toast";
  toast.textContent = msg;
  elements.toastContainer.appendChild(toast);
  setTimeout(() => toast.remove(), 2400);
}

// SOUND EFFECTS
function toggleSound() {
  state.soundEnabled = !state.soundEnabled;
  localStorage.setItem("cfat_sound", state.soundEnabled);
  updateSoundUI();
  showToast(state.soundEnabled ? "Audio alerts on" : "Audio muted");
}

function updateSoundUI() {
  if (state.soundEnabled) {
    elements.soundIconOn.classList.remove("hidden");
    elements.soundIconOff.classList.add("hidden");
  } else {
    elements.soundIconOn.classList.add("hidden");
    elements.soundIconOff.classList.remove("hidden");
  }
}

function playChime(kind = "msg") {
  if (!state.soundEnabled) return;
  try {
    if (!state.audioCtx) {
      state.audioCtx = new (window.AudioContext || window.webkitAudioContext)();
    }
    if (state.audioCtx.state === "suspended") {
      state.audioCtx.resume();
    }

    const osc = state.audioCtx.createOscillator();
    const gain = state.audioCtx.createGain();
    osc.connect(gain);
    gain.connect(state.audioCtx.destination);

    const now = state.audioCtx.currentTime;
    if (kind === "msg") {
      osc.frequency.setValueAtTime(520, now);
      osc.frequency.exponentialRampToValueAtTime(780, now + 0.08);
      gain.gain.setValueAtTime(0.06, now);
      gain.gain.exponentialRampToValueAtTime(0.001, now + 0.18);
      osc.start(now);
      osc.stop(now + 0.18);
    } else if (kind === "join") {
      osc.frequency.setValueAtTime(440, now);
      osc.frequency.exponentialRampToValueAtTime(550, now + 0.08);
      gain.gain.setValueAtTime(0.05, now);
      gain.gain.exponentialRampToValueAtTime(0.001, now + 0.18);
      osc.start(now);
      osc.stop(now + 0.18);
    }
  } catch (_) {}
}

function getAvatarColor(name) {
  let hash = 0;
  for (let i = 0; i < name.length; i++) {
    hash = (hash << 5) - hash + name.charCodeAt(i);
    hash |= 0;
  }
  return AVATAR_PALETTE[Math.abs(hash) % AVATAR_PALETTE.length];
}

function formatTime(ts) {
  const d = ts ? new Date(ts) : new Date();
  return d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
}

function escapeHTML(str) {
  return String(str)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#039;");
}

// ============================================================
// INLINE FILE EDITOR & RESEND
// ============================================================

function isTextFile(filename, uint8Array) {
  const textExtensions = [
    "txt", "text", "md", "markdown", "json", "js", "mjs", "cjs", "jsx", "ts", "tsx",
    "html", "htm", "css", "scss", "sass", "less", "py", "c", "cpp", "h", "hpp",
    "cs", "java", "go", "rs", "php", "rb", "sh", "bash", "zsh", "bat", "cmd",
    "ps1", "yaml", "yml", "toml", "ini", "conf", "config", "env", "xml", "svg",
    "sql", "csv", "tsv", "log", "diff", "patch", "dockerfile", "gitignore"
  ];
  const parts = (filename || "").toLowerCase().split(".");
  const ext = parts.length > 1 ? parts.pop() : "";
  if (ext && textExtensions.includes(ext)) return true;
  if ((filename || "").startsWith(".") && textExtensions.includes((filename || "").slice(1).toLowerCase())) return true;

  if (uint8Array && uint8Array.length > 0) {
    const sampleLen = Math.min(uint8Array.length, 2048);
    for (let i = 0; i < sampleLen; i++) {
      if (uint8Array[i] === 0) return false;
    }
    try {
      new TextDecoder("utf-8", { fatal: true }).decode(uint8Array.subarray(0, sampleLen));
      return true;
    } catch (_) {
      return false;
    }
  }
  return false;
}

function openFileEditor(transferId) {
  const fileData = state.fileRegistry[transferId] || state.incomingTransfers[transferId] || state.outgoingTransfers[transferId];
  if (!fileData) {
    return showToast("File data not available");
  }

  const rawBytes = fileData.rawBytes || fileData.payload;
  let text = "";
  if (rawBytes) {
    try {
      text = new TextDecoder("utf-8").decode(rawBytes);
    } catch (err) {
      console.error("Failed to decode text:", err);
      return showToast("Cannot edit non-UTF8 file");
    }
  }

  state.activeEditingTransferId = transferId;
  if (elements.editorFilename) {
    elements.editorFilename.value = fileData.filename || "demo.txt";
  }
  if (elements.fileEditorTextarea) {
    elements.fileEditorTextarea.value = text;
  }
  updateEditorStats();

  if (elements.fileEditorModal) {
    elements.fileEditorModal.classList.remove("hidden");
    elements.fileEditorModal.setAttribute("aria-hidden", "false");
    setTimeout(() => {
      elements.fileEditorTextarea?.focus();
    }, 50);
  }
}

function closeFileEditor() {
  if (elements.fileEditorModal) {
    elements.fileEditorModal.classList.add("hidden");
    elements.fileEditorModal.setAttribute("aria-hidden", "true");
  }
  state.activeEditingTransferId = null;
}

function handleModalBackdropClick(event) {
  if (event.target === elements.fileEditorModal) {
    closeFileEditor();
  }
}

function updateEditorStats() {
  if (!elements.fileEditorTextarea || !elements.editorStatsInfo) return;
  const val = elements.fileEditorTextarea.value || "";
  const lines = val ? val.split("\n").length : 0;
  const chars = val.length;
  const bytes = new Blob([val]).size;
  elements.editorStatsInfo.textContent = `Lines: ${lines.toLocaleString()} · Chars: ${chars.toLocaleString()} · ${humanSize(bytes)}`;
}

function handleEditorKeydown(e) {
  if ((e.ctrlKey || e.metaKey) && e.key === "Enter") {
    e.preventDefault();
    saveAndResendFile();
    return;
  }
  if (e.key === "Escape") {
    e.preventDefault();
    closeFileEditor();
    return;
  }
  if (e.key === "Tab") {
    e.preventDefault();
    const textarea = e.target;
    const start = textarea.selectionStart;
    const end = textarea.selectionEnd;
    const val = textarea.value;
    textarea.value = val.substring(0, start) + "  " + val.substring(end);
    textarea.selectionStart = textarea.selectionEnd = start + 2;
    updateEditorStats();
  }
}

async function saveAndResendFile() {
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
    return showToast("Not connected to room");
  }

  const text = elements.fileEditorTextarea ? elements.fileEditorTextarea.value : "";
  let filename = elements.editorFilename ? elements.editorFilename.value.trim() : "";
  if (!filename) filename = "demo.txt";

  if (new Blob([text]).size > MAX_FILE) return showToast("File too large (5 MiB limit)");
  if (!state.joined) return showToast("Waiting for room connection");
  const originalSender = state.fileRegistry[state.activeEditingTransferId]?.originalSender;
  closeFileEditor();

  const blob = new Blob([text], { type: "text/plain;charset=utf-8" });
  const file = new File([blob], filename, { type: "text/plain;charset=utf-8" });

  showToast(`Broadcasting edited ${filename}...`);
  await sendFile(file, originalSender);
}

function downloadEditedFile() {
  const text = elements.fileEditorTextarea ? elements.fileEditorTextarea.value : "";
  let filename = elements.editorFilename ? elements.editorFilename.value.trim() : "";
  if (!filename) filename = "edited_file.txt";

  const blob = new Blob([text], { type: "text/plain;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  triggerDownload(url, filename);
  showToast(`Saved copy of ${filename}`);
  setTimeout(() => URL.revokeObjectURL(url), 10000);
}

window.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    if (elements.imageLightboxModal && !elements.imageLightboxModal.classList.contains("hidden")) {
      closeImageLightbox();
      return;
    }
    if (elements.fileEditorModal && !elements.fileEditorModal.classList.contains("hidden")) {
      closeFileEditor();
      return;
    }
  }
});

// ============================================================
// REMOTE CAMERA & CAPTURE ENGINE
// ============================================================

function isImageFile(filename) {
  const parts = (filename || "").toLowerCase().split(".");
  const ext = parts.length > 1 ? parts.pop() : "";
  return ["jpg", "jpeg", "png", "gif", "webp", "svg", "bmp"].includes(ext);
}

function stopMediaStreamTracks(stream) {
  if (stream && typeof stream.getTracks === "function") {
    stream.getTracks().forEach((track) => {
      try { track.stop(); } catch (_) {}
    });
  }
}

async function initCameraDevices() {
  if (!navigator.mediaDevices || !navigator.mediaDevices.enumerateDevices) {
    return [];
  }
  try {
    const devices = await navigator.mediaDevices.enumerateDevices();
    const videoDevices = devices.filter((d) => d.kind === "videoinput");
    state.availableCameras = videoDevices;

    const select = elements.viewfinderCameraSelect;
    if (!select) return videoDevices;

    select.innerHTML = "";
    if (videoDevices.length === 0) {
      select.innerHTML = `<option value="">No cameras found</option>`;
      return [];
    }

    videoDevices.forEach((dev, idx) => {
      const opt = document.createElement("option");
      opt.value = dev.deviceId;
      const label = (dev.label || "").toLowerCase();
      let friendlyName = "";

      if (label.includes("ultra") || label.includes("0.5") || label.includes("wide angle")) {
        friendlyName = `📐 Ultra Wide (${idx + 1})`;
      } else if (label.includes("tele") || label.includes("zoom") || label.includes("2x") || label.includes("3x") || label.includes("5x")) {
        friendlyName = `🔭 Telephoto (${idx + 1})`;
      } else if (label.includes("front") || label.includes("selfie") || label.includes("user")) {
        friendlyName = `🤳 Front Camera (${idx + 1})`;
      } else if (label.includes("back") || label.includes("rear") || label.includes("environment")) {
        friendlyName = `📷 Main Camera (${idx + 1})`;
      } else if (dev.label) {
        friendlyName = `📷 ${dev.label}`;
      } else {
        friendlyName = `📷 Camera ${idx + 1}`;
      }

      opt.textContent = friendlyName;
      if (dev.deviceId === state.activeCameraDeviceId) {
        opt.selected = true;
      }
      select.appendChild(opt);
    });

    return videoDevices;
  } catch (err) {
    console.warn("Camera enumeration error:", err);
    return [];
  }
}

async function toggleCaptureDeviceMode() {
  if (state.isCaptureArmed) {
    stopCaptureDevice();
  } else {
    await startCaptureDevice();
  }
}

async function startCaptureDevice(preferredDeviceId = "") {
  if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
    return showToast("Camera API not supported on this browser");
  }

  try {
    stopMediaStreamTracks(state.captureStream);

    const constraints = {
      video: preferredDeviceId
        ? { deviceId: { exact: preferredDeviceId }, width: { ideal: 1920 }, height: { ideal: 1080 } }
        : { facingMode: { ideal: "environment" }, width: { ideal: 1920 }, height: { ideal: 1080 } },
      audio: false,
    };

    const stream = await navigator.mediaDevices.getUserMedia(constraints);
    state.captureStream = stream;
    state.isCaptureArmed = true;

    const track = stream.getVideoTracks()[0];
    if (track) {
      const settings = track.getSettings ? track.getSettings() : {};
      state.activeCameraDeviceId = settings.deviceId || preferredDeviceId || "";
    }

    if (elements.viewfinderVideo) {
      elements.viewfinderVideo.srcObject = stream;
      try {
        await elements.viewfinderVideo.play();
      } catch (_) {}
    }

    await initCameraDevices();

    if (elements.captureViewfinder) {
      elements.captureViewfinder.classList.remove("hidden");
    }
    if (elements.makeCaptureBtn) {
      elements.makeCaptureBtn.classList.add("active");
      elements.makeCaptureBtn.title = "Camera active (click to turn off)";
    }

    broadcastCaptureStatus(true);
    updateCaptureTriggerButtonVisibility();
    showToast("Camera armed. Other devices can now take photos.");
  } catch (err) {
    console.error("Camera access failed:", err);
    showToast(`Camera error: ${err.message || err.name}`);
    stopCaptureDevice();
  }
}

function stopCaptureDevice() {
  state.isCaptureArmed = false;
  stopMediaStreamTracks(state.captureStream);
  state.captureStream = null;

  if (elements.viewfinderVideo) {
    elements.viewfinderVideo.srcObject = null;
  }
  if (elements.captureViewfinder) {
    elements.captureViewfinder.classList.add("hidden");
  }
  if (elements.makeCaptureBtn) {
    elements.makeCaptureBtn.classList.remove("active");
    elements.makeCaptureBtn.title = "Make this a capture device";
  }

  broadcastCaptureStatus(false);
  updateCaptureTriggerButtonVisibility();
  showToast("Camera turned off");
}

async function switchCameraDevice(deviceId) {
  if (!deviceId) return;
  state.activeCameraDeviceId = deviceId;
  await startCaptureDevice(deviceId);
}

function broadcastCaptureStatus(isArmed) {
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) return;
  state.ws.send(JSON.stringify({
    type: "action",
    action: "capture_status",
    armed: isArmed,
    deviceUser: state.username,
  }));
}

function handlePeerCaptureStatus(sender, packet) {
  if (!sender || sender === state.username) return;
  if (packet.armed) {
    state.remoteCaptureDevices[sender] = true;
    showToast(`📷 ${sender} is ready as a capture camera!`);
  } else {
    delete state.remoteCaptureDevices[sender];
  }
  updateCaptureTriggerButtonVisibility();
}

function updateCaptureTriggerButtonVisibility() {
  const btn = elements.captureTriggerBtn;
  if (!btn) return;
  const armedPeers = Object.keys(state.remoteCaptureDevices).filter(
    (u) => state.remoteCaptureDevices[u] && u !== state.username
  );

  if (armedPeers.length > 0 || state.isCaptureArmed) {
    btn.classList.remove("hidden");
    const span = btn.querySelector(".btn-text");
    if (span) span.textContent = "Capture";
    btn.title = armedPeers.length > 0
      ? `Take photo from ${armedPeers.join(", ")}`
      : "Take photo with camera";
  } else {
    btn.classList.add("hidden");
  }
}

function playShutterSound() {
  if (!state.soundEnabled) return;
  try {
    if (!state.audioCtx) {
      state.audioCtx = new (window.AudioContext || window.webkitAudioContext)();
    }
    const ctx = state.audioCtx;
    if (ctx.state === "suspended") ctx.resume();
    const now = ctx.currentTime;

    const osc1 = ctx.createOscillator();
    const gain1 = ctx.createGain();
    osc1.type = "sine";
    osc1.frequency.setValueAtTime(800, now);
    osc1.frequency.exponentialRampToValueAtTime(150, now + 0.05);
    gain1.gain.setValueAtTime(0.4, now);
    gain1.gain.exponentialRampToValueAtTime(0.01, now + 0.05);
    osc1.connect(gain1);
    gain1.connect(ctx.destination);
    osc1.start(now);
    osc1.stop(now + 0.05);

    const osc2 = ctx.createOscillator();
    const gain2 = ctx.createGain();
    osc2.type = "triangle";
    osc2.frequency.setValueAtTime(600, now + 0.08);
    osc2.frequency.exponentialRampToValueAtTime(100, now + 0.16);
    gain2.gain.setValueAtTime(0.5, now + 0.08);
    gain2.gain.exponentialRampToValueAtTime(0.01, now + 0.16);
    osc2.connect(gain2);
    gain2.connect(ctx.destination);
    osc2.start(now + 0.08);
    osc2.stop(now + 0.16);
  } catch (_) {}
}

function triggerFlashEffect() {
  const flash = elements.viewfinderFlash;
  if (!flash) return;
  flash.classList.remove("hidden");
  flash.classList.add("active");
  setTimeout(() => {
    flash.classList.remove("active");
    setTimeout(() => flash.classList.add("hidden"), 100);
  }, 120);
}

async function takeCameraSnapshotBlob() {
  if (!state.captureStream) return null;
  const track = state.captureStream.getVideoTracks()[0];
  if (!track || track.readyState !== "live") return null;

  triggerFlashEffect();
  playShutterSound();

  if ("ImageCapture" in window) {
    try {
      const imageCapture = new ImageCapture(track);
      const photoBlob = await imageCapture.takePhoto();
      if (photoBlob && photoBlob.size > 0) {
        return photoBlob;
      }
    } catch (err) {
      console.warn("ImageCapture.takePhoto failed, falling back to canvas:", err);
    }
  }

  const video = elements.viewfinderVideo;
  if (!video) return null;

  const w = video.videoWidth || 1920;
  const h = video.videoHeight || 1080;
  const canvas = document.createElement("canvas");
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext("2d");
  ctx.drawImage(video, 0, 0, w, h);

  return new Promise((resolve) => {
    canvas.toBlob((blob) => resolve(blob), "image/jpeg", 0.92);
  });
}

async function captureLocalStill() {
  if (!state.isCaptureArmed) return;
  showToast("Snapping photo...");
  const blob = await takeCameraSnapshotBlob();
  if (!blob) return showToast("Failed to capture photo frame");

  const timestamp = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
  const filename = `photo_${state.username}_${timestamp}.jpg`;
  const file = new File([blob], filename, { type: "image/jpeg" });
  await sendFile(file);
}

async function handleRemoteCaptureTrigger(packet) {
  if (!state.isCaptureArmed) return;
  const requester = packet.requestedBy || packet.fromUser || "peer";
  showToast(`Photo triggered by ${requester}`);

  const blob = await takeCameraSnapshotBlob();
  if (!blob) return console.warn("Failed to capture photo for remote trigger");

  const timestamp = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
  const filename = `photo_${state.username}_${timestamp}.jpg`;
  const file = new File([blob], filename, { type: "image/jpeg" });
  await sendFile(file);
}

function triggerRemoteCapture() {
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
    return showToast("Not connected to room");
  }

  const armedPeers = Object.keys(state.remoteCaptureDevices).filter(
    (u) => state.remoteCaptureDevices[u] && u !== state.username
  );

  if (armedPeers.length === 0 && state.isCaptureArmed) {
    return captureLocalStill();
  }

  if (armedPeers.length === 0) {
    return showToast("No capture camera device online in this room");
  }

  state.ws.send(JSON.stringify({
    type: "action",
    action: "capture_trigger",
    requestedBy: state.username,
  }));

  showToast(`Triggering remote photo on ${armedPeers.join(", ")}...`);
  playShutterSound();
}

function toggleViewfinderMinimize() {
  if (!elements.captureViewfinder) return;
  state.isViewfinderMinimized = !state.isViewfinderMinimized;
  elements.captureViewfinder.classList.toggle("minimized", state.isViewfinderMinimized);
  const minIcon = elements.vfMinIcon;
  if (minIcon) {
    minIcon.innerHTML = state.isViewfinderMinimized
      ? `<rect x="5" y="5" width="14" height="14" stroke-width="2.5" fill="none"></rect>`
      : `<line x1="5" y1="12" x2="19" y2="12"></line>`;
  }
}

const lightboxState = {
  url: "",
  filename: "",
  zoom: 1,
  fitScale: 1,
  panX: 0,
  panY: 0,
  natW: 0,
  natH: 0,
};

function applyLightboxTransform() {
  if (!elements.lightboxImg) return;
  elements.lightboxImg.style.transform = `translate(${lightboxState.panX}px, ${lightboxState.panY}px) scale(${lightboxState.zoom})`;
  if (elements.lightboxZoomLabel) {
    elements.lightboxZoomLabel.textContent = `${Math.round(lightboxState.zoom * 100)}%`;
  }
}

function setLightboxZoomAt(newZoom, clientX = null, clientY = null) {
  const clamped = Math.min(8, Math.max(0.08, newZoom));
  if (clientX !== null && clientY !== null && elements.lightboxStage) {
    const rect = elements.lightboxStage.getBoundingClientRect();
    const cx = rect.left + rect.width / 2;
    const cy = rect.top + rect.height / 2;
    const dx = clientX - cx;
    const dy = clientY - cy;
    const ratio = clamped / lightboxState.zoom;
    lightboxState.panX = dx - ratio * (dx - lightboxState.panX);
    lightboxState.panY = dy - ratio * (dy - lightboxState.panY);
  }
  lightboxState.zoom = clamped;
  applyLightboxTransform();
}

function adjustLightboxZoom(factor) {
  setLightboxZoomAt(lightboxState.zoom * factor);
}

function toggleLightboxActualSize() {
  const nearActual = Math.abs(lightboxState.zoom - 1) < 0.03;
  lightboxState.panX = 0;
  lightboxState.panY = 0;
  lightboxState.zoom = nearActual ? lightboxState.fitScale : 1;
  applyLightboxTransform();
}

function copyLightboxImage(btnEl) {
  if (lightboxState.url) {
    copyImageToClipboard(lightboxState.url, btnEl);
  }
}

function openImageLightbox(url, filename) {
  if (!elements.imageLightboxModal || !elements.lightboxImg) return;
  const img = elements.lightboxImg;

  lightboxState.url = url;
  lightboxState.filename = filename || "Photo";
  lightboxState.zoom = 1;
  lightboxState.fitScale = 1;
  lightboxState.panX = 0;
  lightboxState.panY = 0;

  if (elements.lightboxCaption) {
    elements.lightboxCaption.textContent = lightboxState.filename;
  }
  if (elements.lightboxResBadge) {
    elements.lightboxResBadge.classList.add("hidden");
    elements.lightboxResBadge.textContent = "";
  }
  if (elements.lightboxDownloadLink) {
    elements.lightboxDownloadLink.href = url;
    elements.lightboxDownloadLink.download = filename || "photo.jpg";
  }

  elements.imageLightboxModal.classList.remove("hidden");
  elements.imageLightboxModal.setAttribute("aria-hidden", "false");

  img.onload = () => {
    const natW = img.naturalWidth || img.width;
    const natH = img.naturalHeight || img.height;
    lightboxState.natW = natW;
    lightboxState.natH = natH;

    if (elements.lightboxResBadge && natW && natH) {
      elements.lightboxResBadge.textContent = `${natW} × ${natH}`;
      elements.lightboxResBadge.classList.remove("hidden");
    }

    if (elements.lightboxStage && natW && natH) {
      const rect = elements.lightboxStage.getBoundingClientRect();
      lightboxState.fitScale = Math.min(1, (rect.width * 0.96) / natW, (rect.height * 0.96) / natH);
      // Open at full native resolution (1:1) when it fits, or fit-to-stage if larger than screen
      lightboxState.zoom = lightboxState.fitScale;
    }
    lightboxState.panX = 0;
    lightboxState.panY = 0;
    applyLightboxTransform();
  };

  img.src = url;
  applyLightboxTransform();
}

function closeImageLightbox() {
  if (!elements.imageLightboxModal) return;
  elements.imageLightboxModal.classList.add("hidden");
  elements.imageLightboxModal.setAttribute("aria-hidden", "true");
  if (elements.lightboxImg) {
    elements.lightboxImg.onload = null;
    elements.lightboxImg.src = "";
  }
  lightboxState.url = "";
}

function initLightboxZoom() {
  const stage = elements.lightboxStage;
  if (!stage) return;

  // Scroll wheel to zoom in / zoom out around cursor
  stage.addEventListener("wheel", (e) => {
    e.preventDefault();
    const factor = e.deltaY < 0 ? 1.15 : 1 / 1.15;
    setLightboxZoomAt(lightboxState.zoom * factor, e.clientX, e.clientY);
  }, { passive: false });

  // Double-click to toggle Fit vs 100% Full Resolution
  stage.addEventListener("dblclick", (e) => {
    e.preventDefault();
    toggleLightboxActualSize();
  });

  // Mouse drag to pan
  let isPanning = false;
  let startX = 0;
  let startY = 0;
  let startPanX = 0;
  let startPanY = 0;

  stage.addEventListener("mousedown", (e) => {
    if (e.button !== 0) return;
    isPanning = true;
    startX = e.clientX;
    startY = e.clientY;
    startPanX = lightboxState.panX;
    startPanY = lightboxState.panY;
    stage.classList.add("dragging");
  });

  window.addEventListener("mousemove", (e) => {
    if (!isPanning) return;
    lightboxState.panX = startPanX + (e.clientX - startX);
    lightboxState.panY = startPanY + (e.clientY - startY);
    applyLightboxTransform();
  });

  window.addEventListener("mouseup", () => {
    if (!isPanning) return;
    isPanning = false;
    stage.classList.remove("dragging");
  });

  // Touch pan & pinch-to-zoom for mobile
  let pinchDist = 0;
  let pinchStartZoom = 1;

  stage.addEventListener("touchstart", (e) => {
    if (e.touches.length === 1) {
      isPanning = true;
      startX = e.touches[0].clientX;
      startY = e.touches[0].clientY;
      startPanX = lightboxState.panX;
      startPanY = lightboxState.panY;
    } else if (e.touches.length === 2) {
      isPanning = false;
      pinchDist = Math.hypot(
        e.touches[0].clientX - e.touches[1].clientX,
        e.touches[0].clientY - e.touches[1].clientY
      );
      pinchStartZoom = lightboxState.zoom;
    }
  }, { passive: false });

  stage.addEventListener("touchmove", (e) => {
    e.preventDefault();
    if (e.touches.length === 1 && isPanning) {
      lightboxState.panX = startPanX + (e.touches[0].clientX - startX);
      lightboxState.panY = startPanY + (e.touches[0].clientY - startY);
      applyLightboxTransform();
    } else if (e.touches.length === 2 && pinchDist > 0) {
      const dist = Math.hypot(
        e.touches[0].clientX - e.touches[1].clientX,
        e.touches[0].clientY - e.touches[1].clientY
      );
      const midX = (e.touches[0].clientX + e.touches[1].clientX) / 2;
      const midY = (e.touches[0].clientY + e.touches[1].clientY) / 2;
      setLightboxZoomAt(pinchStartZoom * (dist / pinchDist), midX, midY);
    }
  }, { passive: false });

  stage.addEventListener("touchend", () => {
    isPanning = false;
    pinchDist = 0;
  });
}

function initViewfinderDrag() {
  const handle = elements.viewfinderDragHandle;
  const container = elements.captureViewfinder;
  if (!handle || !container) return;

  let isDragging = false;
  let startX = 0, startY = 0;
  let initialLeft = 0, initialTop = 0;

  function onStart(e) {
    if (e.target.closest("button") || e.target.closest("select")) return;
    isDragging = true;
    const clientX = e.touches ? e.touches[0].clientX : e.clientX;
    const clientY = e.touches ? e.touches[0].clientY : e.clientY;
    startX = clientX;
    startY = clientY;

    const rect = container.getBoundingClientRect();
    initialLeft = rect.left;
    initialTop = rect.top;

    container.style.bottom = "auto";
    container.style.right = "auto";
    container.style.left = `${initialLeft}px`;
    container.style.top = `${initialTop}px`;
  }

  function onMove(e) {
    if (!isDragging) return;
    const clientX = e.touches ? e.touches[0].clientX : e.clientX;
    const clientY = e.touches ? e.touches[0].clientY : e.clientY;
    const dx = clientX - startX;
    const dy = clientY - startY;

    const newLeft = Math.max(10, Math.min(window.innerWidth - container.offsetWidth - 10, initialLeft + dx));
    const newTop = Math.max(10, Math.min(window.innerHeight - container.offsetHeight - 10, initialTop + dy));

    container.style.left = `${newLeft}px`;
    container.style.top = `${newTop}px`;
  }

  function onEnd() {
    isDragging = false;
  }

  handle.addEventListener("mousedown", onStart);
  window.addEventListener("mousemove", onMove);
  window.addEventListener("mouseup", onEnd);

  handle.addEventListener("touchstart", onStart, { passive: true });
  window.addEventListener("touchmove", onMove, { passive: true });
  window.addEventListener("touchend", onEnd);
}
