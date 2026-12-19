/**
 * cli-chat (dev) — Web-Native Terminal Client
 * Real-time terminal chat, room hosting/joining, whisper messaging,
 * auto-accept file sharing, and target file auto-sync.
 *
 * Connected by default to CFAT Edge Worker relay:
 *   api.cfat.site / chat.cfat.site
 *
 * Commands:
 *   /help               — show command list
 *   /list               — show online users in the room
 *   /room [name]        — show current room or switch room
 *   /ls                 — list files in current directory
 *   /dir                — show current working directory
 *   /send <path>        — offer a file to the room
 *   /target <path>      — watch a file and auto-send whenever updated/saved
 *   /target off         — stop watching target file
 *   /w <user> <msg>     — private (whisper) message
 *   /quit               — disconnect and exit
 */

"use strict";

const readline = require("readline");
const fs       = require("fs");
const path     = require("path");
const zlib     = require("zlib");
const crypto   = require("crypto");

let WebSocketClient = null;
try {
    WebSocketClient = require("ws");
} catch {
    try {
        WebSocketClient = require(path.join(__dirname, "node_modules", "ws"));
    } catch {
        WebSocketClient = globalThis.WebSocket || null;
    }
}

const STEALTH = process.argv.includes("-s");

/* ─── Config ────────────────────────────────────────────────────── */

const CFAT_WS_URL            = getArgValue("--ws-url") || "wss://api.cfat.site/ws";
const CFAT_DEFAULT_ROOM      = "6767";

const MAX_USERNAME_LEN       = 24;
const MAX_ROOM_NAME_LEN      = 35;
const WEB_FILE_SLICE         = 16 * 1024; // 16 KB raw payload per chunk (< 32KB/64KB frame limits)
const WEB_CHUNK_PACE_MS      = 25;        // 25ms pacing (~40 msgs/sec, fast and smooth under 800/5s limit)
const WEB_PING_INTERVAL_MS   = 3_000;     // Cloudflare Worker keepalive ping
const CONNECT_TIMEOUT_MS     = 15_000;
const CONNECT_MAX            = 97;
const CONNECT_DURATION       = 15_000;
const CONNECT_STEP           = CONNECT_DURATION / CONNECT_MAX;
const BAR_WIDTH              = 24;

/* ─── ANSI colours (no dependencies) ───────────────────────────── */

const c = STEALTH || process.env.GLU_NATIVE_WINDOW
    ? new Proxy({}, { get: () => "" })
    : {
        reset:   "\x1b[0m",
        bold:    "\x1b[1m",
        dim:     "\x1b[2m",
        red:     "\x1b[31m",
        green:   "\x1b[32m",
        yellow:  "\x1b[33m",
        blue:    "\x1b[34m",
        magenta: "\x1b[35m",
        cyan:    "\x1b[36m",
        gray:    "\x1b[90m",
      };

/* ─── State ─────────────────────────────────────────────────────── */

let username         = getArgValue("--user") || getArgValue("-u") || "";
let room             = getArgValue("--room") || getArgValue("-r") || "";

// WebSocket handles
let webSocket        = null;
let webPingTimer     = null;

const CLIENT_INSTANCE_ID = "cli-" + crypto.createHash("sha256")
    .update(process.env.GLU_SESSION || crypto.randomBytes(16)).digest("hex").slice(0, 24);
let usernameTaken    = false;

let connected        = false;
let lastJoinedRoom   = null;
let quitting         = false;
let rl               = null;
let connectTimer     = null;
let connectProgress  = 0;
let connectionAttempt = null;
let reconnectTimer   = null;
let retryCount       = 0;
let pendingListPrint = false;

/** Online users in current room */
const roomUsers = new Set();

/** Outgoing transfers currently sending or recently finished */
const outgoingTransfers       = new Map();
const recentOutgoingTransfers = new Map();
let outgoingFile              = null; // active outgoing transfer for progress bar

/** Incoming transfers being reassembled */
const incomingTransfers       = new Map();
let incomingFile              = null; // active incoming transfer for progress bar

/** Target file auto-send watcher */
let targetFilePath           = null;
let targetWatcher            = null;
let targetDebounceTimer      = null;
let targetLastFileHash = "";
let targetPendingUpdateTimer = null;
let pendingStartupTarget = null;
const session = process.env.GLU_SESSION;
const statePath = session && path.join(require("os").tmpdir(), session + ".json");
const MAX_FILE = 5 * 1024 * 1024;
const receipts = new Map();

// Repeated offers can recover a lost confirmation without writing the file twice.
function reportReceipt(from, id, result, reason = "") {
    const reply = { action: "file_receipt", to: from, id, result, reason };
    const key = JSON.stringify([from, id]);
    receipts.set(key, reply);
    setTimeout(() => {
        if (receipts.get(key) === reply) receipts.delete(key);
    }, 180_000).unref();
    sendWebAction(reply);
}

function saveSession() {
    if (!statePath || !rl) return;
    try {
        fs.writeFileSync(statePath + ".tmp", JSON.stringify({ username, room, targetFilePath, targetLastFileHash }));
        fs.renameSync(statePath + ".tmp", statePath);
    } catch (err) {
        print("Could not save restart state: " + err.message);
    }
}

if (session) {
    try {
        const state = JSON.parse(fs.readFileSync(statePath, "utf8"));
        username = state.username;
        room = state.room;
        pendingStartupTarget = state.targetFilePath;
        targetLastFileHash = state.targetLastFileHash;
    } catch {}
    // Keep file selections independent of readline, including login and rename prompts.
    const picker = require("net").createServer(socket => {
        let file = "";
        socket.setEncoding("utf16le");
        socket.on("error", () => {});
        socket.on("data", chunk => { file += chunk; });
        socket.on("end", () => {
            if (!path.isAbsolute(file)) return;
            if (rl) setTargetFile(file);
            else {
                pendingStartupTarget = file;
                targetLastFileHash = "";
            }
        });
    });
    picker.on("error", err => console.error("File picker unavailable:", err.message));
    picker.listen("\\\\.\\pipe\\" + session);
}

/* ─── Boot Flow ─────────────────────────────────────────────────── */

(async function boot() {
    showHeader();

    try {
        while (!username) {
            username = await askQuestion(`${c.bold}Username: ${c.reset}`);
        }
        username = sanitizeUsername(username);

        if (!room) {
            const roomInput = await askQuestion(
                `${c.bold}Room code ${c.gray}(press Enter for default ${CFAT_DEFAULT_ROOM})${c.reset}${c.bold}: ${c.reset}`
            );
            room = sanitizeRoomName(roomInput) || CFAT_DEFAULT_ROOM;
        } else {
            room = sanitizeRoomName(room);
        }

        console.log(
            `${c.gray}Backend:${c.reset} ${c.bold}web_server${c.reset} ${c.gray}(api.cfat.site / chat.cfat.site)${c.reset} ` +
            `${c.gray}| User:${c.reset} ${c.bold}${username}${c.reset} ` +
            `${c.gray}| Room:${c.reset} ${c.bold}${c.cyan}${room}${c.reset}`
        );
    } catch {
        process.exit(1);
    }

    startChat();
    if (pendingStartupTarget) {
        const startupTarget = pendingStartupTarget;
        pendingStartupTarget = null;
        setTargetFile(startupTarget, targetLastFileHash);
    }
})();

/* ─── Helpers ───────────────────────────────────────────────────── */

function getArgValue(flag) {
    const idx = process.argv.indexOf(flag);
    if (idx !== -1 && idx + 1 < process.argv.length) {
        return process.argv[idx + 1];
    }
    const prefix = `${flag}=`;
    const inline = process.argv.find((a) => a.startsWith(prefix));
    if (inline) return inline.slice(prefix.length);
    return null;
}

function sanitizeUsername(name) {
    return String(name || "").trim().slice(0, MAX_USERNAME_LEN);
}

function sanitizeRoomName(name) {
    return String(name || "").trim().slice(0, MAX_ROOM_NAME_LEN);
}

function showHeader() {
    if (STEALTH) return;
    console.clear();
    console.log(
        `\n${c.bold}${c.cyan}  cli-chat (dev)${c.reset}  ${c.gray}web terminal messenger (chat.cfat.site)${c.reset}\n` +
        `${c.gray}  Direct WebSocket Edge Relay · Type /help for command list${c.reset}\n`
    );
}

function askQuestion(query) {
    return new Promise((resolve) => {
        const queryRl = readline.createInterface({
            input: process.stdin,
            output: process.stdout,
        });
        queryRl.question(query, (ans) => {
            queryRl.close();
            resolve(ans.trim());
        });
    });
}

/* ─── Chat Readline Lifecycle ──────────────────────────────────── */

function startChat() {
    rl = readline.createInterface({
        input: process.stdin,
        output: process.stdout,
        prompt: `${c.bold}${c.green}${username}${c.reset}: `,
    });

    rl.on("line", handleInput);
    rl.on("close", () => {
        if (targetWatcher) fs.unwatchFile(targetFilePath, targetWatcher);
        if (!quitting) {
            quitting = true;
            cleanupConnection();
            process.exit(0);
        }
    });

    connect(false);
}

function updatePrompt() {
    if (!rl) return;
    rl.setPrompt(`${c.bold}${c.green}${username}${c.reset}: `);
}

function promptInput(preserveCursor = false) {
    if (!rl || quitting || process.env.GLU_NATIVE_WINDOW) return;
    rl.prompt(preserveCursor);
}

/* ─── Connection Management ────────────────────────────────────── */

function connect(isReconnect = false) {
    if (quitting) return;
    cleanupConnection(isReconnect);

    if (!WebSocketClient) {
        print(`${c.red}[Error] WebSocket client module not available. Run: npm install ws${c.reset}`);
        return;
    }

    const attempt = {
        backend: "web_server",
        completed: false,
        failed: false,
        reconnect: isReconnect,
        timeoutTimer: null,
    };
    connectionAttempt = attempt;
    saveSession();

    if (!isReconnect) {
        startConnectProgress("Connecting to api.cfat.site…");
    }

    attempt.timeoutTimer = setTimeout(() => {
        if (connectionAttempt !== attempt || attempt.completed || attempt.failed) return;
        attempt.failed = true;
        handleConnectionDrop(attempt, "Connection to api.cfat.site timed out");
    }, CONNECT_TIMEOUT_MS);

    const wsUrl = `${CFAT_WS_URL}?room=${encodeURIComponent(room)}&user=${encodeURIComponent(username)}&clientId=${encodeURIComponent(CLIENT_INSTANCE_ID)}&game=chat`;

    try {
        const ws = new WebSocketClient(wsUrl);
        webSocket = ws;

        ws.on("open", () => {
            if (connectionAttempt !== attempt || attempt.failed) {
                try { ws.close(); } catch (_) {}
                return;
            }

            usernameTaken = false;
            attempt.lastReply = Date.now();

            webPingTimer = setInterval(() => {
                if (connectionAttempt !== attempt) return;
                if (Date.now() - attempt.lastReply >= 5 * WEB_PING_INTERVAL_MS) {
                    handleConnectionDrop(attempt, "Heartbeat timed out");
                    return;
                }
                try {
                    ws.send(JSON.stringify({ type: "ping" }));
                    if (attempt.joined && roomUsers.size > 1) {
                        sendWebAction({ action: "peer_ping", id: Date.now(), excludeSelf: true });
                    }
                } catch (err) {
                    handleConnectionDrop(attempt, err.message);
                }
            }, WEB_PING_INTERVAL_MS);
        });

        ws.on("message", (data) => {
            if (connectionAttempt !== attempt || webSocket !== ws) return;
            handleWebFrame(attempt, data);
        });

        ws.on("close", (code, reason) => {
            if (connectionAttempt === attempt) {
                const textReason = reason?.length ? reason.toString() : `code ${code}`;
                if (code === 4003 || usernameTaken) {
                    finishConnectProgress();
                    cleanupConnection();
                    print(`${c.red}[System] Handle "${username}" is already in use in room ${room}.${c.reset}`);
                    promptRename();
                    return;
                }
                handleConnectionDrop(attempt, textReason);
            }
        });

        ws.on("error", (err) => {
            if (connectionAttempt === attempt) {
                handleConnectionDrop(attempt, err.message);
            }
        });
    } catch (err) {
        handleConnectionDrop(attempt, err.message);
    }
}

function handleWebFrame(attempt, raw) {
    let msg;
    try {
        msg = JSON.parse(raw.toString("utf8"));
    } catch {
        return;
    }

    if (!msg || typeof msg !== "object") return;

    // 1. Room State (initial snapshot)
    if (msg.type === "room_state") {
        if (!attempt.joined) {
            clearTimeout(attempt.timeoutTimer);
            attempt.completed = true;
            attempt.joined = true;
            connected = true;
            if (attempt.reconnect && lastJoinedRoom === room) {
                sendWebAction({ action: "peer_reconnected", excludeSelf: true });
            }
            lastJoinedRoom = room;
            finishConnectProgress();
            print(`${c.green}[System] Connected · Room ${room} · User ${username}${c.reset}`);
            promptInput();
            resumeTransfers();
            handleTargetFileUpdate();
        }
        roomUsers.clear();
        roomUsers.add(username);
        if (Array.isArray(msg.users)) {
            for (const u of msg.users) {
                const clean = String(u || "").trim();
                if (clean) roomUsers.add(clean);
            }
        }
        if (pendingListPrint) {
            pendingListPrint = false;
            printUserList();
        }
        return;
    }

    // 2. User Joined notification
    if (msg.type === "user_joined") {
        const joinedUser = String(msg.user || "").trim();
        if (joinedUser) {
            roomUsers.add(joinedUser);
            if (joinedUser.toLowerCase() !== username.toLowerCase()) {
                print(`${c.gray}[System] ${joinedUser} joined the room${c.reset}`);
            }
        }
        if (Array.isArray(msg.users)) {
            for (const u of msg.users) {
                const clean = String(u || "").trim();
                if (clean) roomUsers.add(clean);
            }
        }
        return;
    }

    // 3. User Left notification
    if (msg.type === "user_left") {
        const leftUser = String(msg.user || "").trim();
        if (leftUser) {
            roomUsers.delete(leftUser);
            cleanupUserTransfers(leftUser);
            if (leftUser.toLowerCase() !== username.toLowerCase()) {
                print(`${c.gray}[System] ${leftUser} left the room${c.reset}`);
            }
        }
        if (Array.isArray(msg.users)) {
            roomUsers.clear();
            roomUsers.add(username);
            for (const u of msg.users) {
                const clean = String(u || "").trim();
                if (clean) roomUsers.add(clean);
            }
        }
        return;
    }

    // 4. Standard Chat Message
    if (msg.type === "chat") {
        const sender = String(msg.user || "").trim();
        const text   = String(msg.message || "");
        if (!sender || sender.toLowerCase() === username.toLowerCase()) return; // ignore our own echo
        roomUsers.add(sender);
        print(`${c.bold}${c.blue}${sender}${c.reset}: ${text}`);
        return;
    }

    // 5. Pong Keepalive response
    if (msg.type === "pong") {
        attempt.lastReply = Date.now();
        retryCount = 0;
        return;
    }

    // 6. Action: Whispers and File Transfers
    if (msg.type === "action" || msg.type === "game") {
        handleWebActionPayload(msg);
        return;
    }

    // 7. System notification
    if (msg.type === "system") {
        if (msg.message) {
            print(`${c.yellow}[System] ${msg.message}${c.reset}`);
        }
        return;
    }

    // 8. Server Error
    if (msg.type === "error") {
        if (msg.code === "USERNAME_TAKEN") {
            usernameTaken = true;
        }
        print(`${c.red}[Error] ${msg.error || msg.message || "Server error"}${c.reset}`);
    }
}

function promptRename() {
    usernameTaken = false;
    if (reconnectTimer) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
    }
    if (!rl) {
        askQuestion(`${c.bold}Enter a different handle: ${c.reset}`).then((ans) => {
            const clean = sanitizeUsername(ans);
            if (clean) {
                username = clean;
                connect();
            } else {
                promptRename();
            }
        });
        return;
    }
    rl.question(`\n${c.bold}Enter a different handle: ${c.reset}`, (ans) => {
        const clean = sanitizeUsername(ans);
        if (clean) {
            username = clean;
            rl.setPrompt(`${c.bold}${c.green}${username}${c.reset}: `);
            connect();
        } else {
            promptRename();
        }
    });
}

function handleWebActionPayload(msg) {
    const sender = String(msg.fromUser || msg.user || "").trim();
    const action = String(msg.action || "");

    switch (action) {
        case "peer_ping":
            if (sender && sender !== username && Number.isSafeInteger(msg.id)) {
                sendWebAction({ action: "peer_pong", id: msg.id, to: sender });
            }
            break;
        case "whisper": {
            if (sender && msg.message) {
                if (sender.toLowerCase() === username.toLowerCase()) break;
                print(`${c.magenta}[PM from ${sender}]${c.reset} ${msg.message}`);
            }
            break;
        }

        case "file_offer": {
            const filename   = String(msg.filename || "file").replace(/[/\\]/g, "_");
            const size       = Number(msg.size) || 0;
            const id         = String(msg.id || "");
            const compressed = Boolean(msg.compressed);
            const chunks     = Number(msg.totalChunks) || 0;

            if (!id || !sender || sender.toLowerCase() === username.toLowerCase()) break;

            const receipt = receipts.get(JSON.stringify([sender, id]));
            if (receipt) {
                sendWebAction(receipt);
                break;
            }
            if (!Number.isSafeInteger(size) || size < 0 || size > MAX_FILE ||
                !Number.isInteger(chunks) || chunks < 0 || chunks > 320 ||
                (chunks === 0 && size !== 0)) {
                reportReceipt(sender, id, "failed", "Invalid transfer or over 5 MiB");
                break;
            }
            const existing = incomingTransfers.get(id);
            if (existing) {
                if (existing.from === sender) sendWebAction({ action: "file_accept", to: sender, id });
                break;
            }

            const transfer = {
                backend: "web",
                from: sender,
                id,
                filename,
                target: targetFilePath,
                sha256: msg.sha256,
                size,
                compressed,
                totalChunks: chunks,
                chunks: new Array(Math.max(1, chunks)).fill(null),
                receivedChunks: 0,
                receivedEncodedBytes: 0,
                finalized: false,
                watchdogTimer: null,
                retryCount: 0,
            };
            incomingTransfers.set(id, transfer);
            incomingFile = transfer;

            sendWebAction({ action: "file_accept", to: sender, id });
            print(`${c.yellow}${sender} is sending ${c.bold}${filename}${c.reset}${c.yellow} (${humanSize(size)}) — auto-accepting…${c.reset}`);
            if (size === 0 && chunks === 0) {
                finalizeIncomingTransfer(transfer);
            } else {
                resetIncomingWatchdog(transfer);
            }
            break;
        }

        case "file_receipt": {
            const sent = recentOutgoingTransfers.get(msg.id) || outgoingTransfers.get(msg.id);
            if (sent) print(`[Delivery] ${sender} · ${sent.filename} · ${msg.result} ${msg.reason || ""}`);
            break;
        }

        case "file_accept": {
            const transfer = outgoingTransfers.get(msg.id);
            if (!transfer) break;
            if (sender) transfer.acceptedBy.add(sender);
            if (!transfer.isTransmitting) {
                if (transfer.timer) clearTimeout(transfer.timer);
                transmitWebFile(transfer);
            }
            break;
        }

        case "file_reject": {
            const transfer = outgoingTransfers.get(msg.id);
            if (transfer && sender) {
                transfer.acceptedBy.delete(sender);
            }
            break;
        }

        case "file_request_chunks": {
            const transfer = outgoingTransfers.get(msg.id) || recentOutgoingTransfers.get(msg.id);
            if (!transfer || !sender || !Array.isArray(msg.missing)) break;

            const payload = transfer.payloadBuffer;
            const totalChunks = transfer.totalChunks;
            const missingList = msg.missing.filter((idx) => Number.isInteger(idx) && idx >= 0 && idx < totalChunks);
            let mIdx = 0;

            const retryAttempt = connectionAttempt;
            function sendNextRetryChunk() {
                if (retryAttempt !== connectionAttempt) return;
                if (!connected || mIdx >= missingList.length) {
                    sendWebAction({
                        action: "file_done",
                        to: sender,
                        id: transfer.id,
                        totalChunks,
                    });
                    return;
                }
                const idx = missingList[mIdx++];
                const start = idx * WEB_FILE_SLICE;
                const slice = payload.subarray(start, start + WEB_FILE_SLICE);
                sendWebAction({
                    action: "file_chunk",
                    to: sender,
                    id: transfer.id,
                    i: idx,
                    index: idx,
                    n: totalChunks,
                    totalChunks,
                    d: slice.toString("base64"),
                });
                setTimeout(sendNextRetryChunk, 15);
            }
            sendNextRetryChunk();
            break;
        }

        case "file_chunk": {
            const transfer = incomingTransfers.get(msg.id);
            if (!transfer || transfer.finalized) break;
            if (sender && transfer.from.toLowerCase() !== sender.toLowerCase()) break;

            const idx = Number(msg.index !== undefined ? msg.index : msg.i);
            const total = Number(msg.totalChunks !== undefined ? msg.totalChunks : msg.n);
            const b64 = String(msg.data !== undefined ? msg.data : (msg.d || ""));

            if (!Number.isInteger(idx) || idx < 0 || idx >= transfer.totalChunks || !b64) break;
            if (transfer.chunks[idx] !== null) break; // duplicate chunk

            const chunkBuf = Buffer.from(b64, "base64");
            if (transfer.receivedEncodedBytes + chunkBuf.length > MAX_FILE) {
                reportReceipt(transfer.from, transfer.id, "failed", "Over 5 MiB");
                clearTimeout(transfer.watchdogTimer);
                incomingTransfers.delete(transfer.id);
                if (incomingFile === transfer) incomingFile = null;
                break;
            }
            transfer.retryCount = 0;
            transfer.chunks[idx] = chunkBuf;
            transfer.receivedChunks++;
            transfer.receivedEncodedBytes += chunkBuf.length;

            incomingFile = transfer;
            const approxRawReceived = Math.min(
                transfer.size,
                Math.round((transfer.receivedChunks / transfer.totalChunks) * transfer.size)
            );
            drawProgress("Receiving", approxRawReceived, transfer.size);
            resetIncomingWatchdog(transfer);

            if (transfer.receivedChunks >= transfer.totalChunks) {
                finalizeIncomingTransfer(transfer);
            }
            break;
        }

        case "file_done": {
            const transfer = incomingTransfers.get(msg.id);
            if (!transfer || transfer.finalized) break;
            if (sender && transfer.from.toLowerCase() !== sender.toLowerCase()) break;

            if (transfer.receivedChunks >= transfer.totalChunks) {
                finalizeIncomingTransfer(transfer);
            } else {
                requestMissingChunks(transfer);
            }
            break;
        }

        case "file_cancel": {
            const transfer = incomingTransfers.get(msg.id);
            if (transfer && (!sender || transfer.from.toLowerCase() === sender.toLowerCase())) {
                clearProgress();
                if (transfer.watchdogTimer) clearTimeout(transfer.watchdogTimer);
                print(`${c.red}Transfer cancelled by ${sender || "peer"}.${c.reset}`);
                incomingTransfers.delete(msg.id);
                if (incomingFile === transfer) incomingFile = null;
            }
            break;
        }
    }
}

function sendWebAction(payload) {
    if (!connected || !webSocket || webSocket.readyState !== 1) return false;
    try {
        webSocket.send(JSON.stringify({
            type: "action",
            ...payload,
        }));
        return true;
    } catch {
        return false;
    }
}

function handleConnectionDrop(attempt, reason) {
    if (!attempt || attempt !== connectionAttempt) return;
    const wasConnected = connected;
    cleanupConnection(true);

    if (quitting) return;

    if (wasConnected) {
        print(`${c.yellow}[System] Disconnected (${reason}). Reconnecting…${c.reset}`);
    } else {
        finishConnectProgress();
        print(`${c.yellow}[System] Connection issue (${reason}). Retrying…${c.reset}`);
    }

    const delay = Math.min(1000 * 2 ** retryCount, 15_000);
    retryCount++;
    reconnectTimer = setTimeout(() => connect(true), delay);
}

function cleanupConnection(retrying = false) {
    clearTimeout(connectionAttempt?.timeoutTimer);
    connectionAttempt = null;
    pauseTransfers(retrying);
    connected = false;

    if (webPingTimer) {
        clearInterval(webPingTimer);
        webPingTimer = null;
    }
    if (connectTimer) {
        clearInterval(connectTimer);
        connectTimer = null;
    }
    if (reconnectTimer) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
    }

    if (webSocket) {
        try {
            // ws emits an asynchronous error when aborting a handshake.
            // Leave the guarded error listener attached until the socket closes.
            if (webSocket.readyState !== 3) webSocket.terminate();
        } catch (_) {}
        webSocket = null;
    }

    clearProgress();
}

/* ─── Input Handler ─────────────────────────────────────────────── */

function handleInput(line) {
    const input = line.trim();
    if (!input) {
        promptInput();
        return;
    }

    if (input === "/quit" || input === "/exit") {
        quitting = true;
        if (outgoingFile?.acceptedBy) {
            sendWebAction({ action: "file_cancel", to: outgoingFile.acceptedBy, id: outgoingFile.id });
        }
        print(`${c.gray}Goodbye.${c.reset}`);
        cleanupConnection();
        rl.close();
        process.exit(0);
    }

    if (input === "/help") {
        print(
            `\n${c.bold}Commands:${c.reset}\n` +
            `  ${c.cyan}/list${c.reset}              — show online users in current room\n` +
            `  ${c.cyan}/room [name]${c.reset}       — show current room or switch room\n` +
            `  ${c.cyan}/ls${c.reset}                — list files in current directory\n` +
            `  ${c.cyan}/dir${c.reset}               — show current working directory\n` +
            `  ${c.cyan}/send <path>${c.reset}       — offer a file to the room\n` +
            `  ${c.cyan}/target <path>${c.reset}     — watch file and auto-send on update/save\n` +
            `  ${c.cyan}/target off${c.reset}        — stop watching target file\n` +
            `  ${c.cyan}/w <user> <msg>${c.reset}    — private (whisper) message\n` +
            `  ${c.cyan}/quit${c.reset}              — disconnect and exit\n`
        );
        return;
    }

    if (input === "/list") {
        if (!connected) {
            print(`${c.red}[Error] Not connected.${c.reset}`);
            return;
        }
        printUserList();
        if (webSocket && webSocket.readyState === 1) {
            try { webSocket.send(JSON.stringify({ type: "get_room_state" })); } catch (_) {}
        }
        return;
    }

    if (input === "/room" || input.startsWith("/room ")) {
        const targetRoom = sanitizeRoomName(input.slice(5));
        if (!targetRoom) {
            print(`${c.bold}Current room:${c.reset} ${c.cyan}${room}${c.reset} ${c.gray}(use /room <name> to switch)${c.reset}`);
            return;
        }
        if (!connected) {
            print(`${c.red}[Error] Not connected.${c.reset}`);
            return;
        }
        if (room !== targetRoom && targetFilePath) setTargetFile("off");
        room = targetRoom;
        roomUsers.clear();
        roomUsers.add(username);

        print(`${c.gray}[System] Switching to room:${c.reset} ${c.bold}${c.cyan}${room}${c.reset}…`);
        connect(false);
        return;
    }

    if (input === "/ls") {
        listCurrentDirectory();
        return;
    }

    if (input === "/dir") {
        showCurrentDirectory();
        return;
    }

    if (input.startsWith("/send ")) {
        const filepath = input.slice(6).trim().replace(/^["']|["']$/g, "");
        sendFile(filepath);
        return;
    }

    if (input === "/target") {
        if (targetFilePath) {
            print(`${c.bold}Current target file:${c.reset} ${c.cyan}${targetFilePath}${c.reset} ${c.green}(watching)${c.reset}\n${c.gray}Use /target <path> to change, or /target off to stop.${c.reset}`);
        } else {
            print(`${c.bold}Target auto-sync:${c.reset} ${c.gray}none. Usage: /target <filepath> (e.g. /target myfile.txt)${c.reset}`);
        }
        return;
    }

    if (input.startsWith("/target ")) {
        const targetArg = input.slice(8).trim().replace(/^["']|["']$/g, "");
        setTargetFile(targetArg);
        return;
    }

    if (input.startsWith("/w ")) {
        const parts   = input.slice(3).trim().split(" ");
        const to      = parts.shift();
        const content = parts.join(" ").trim();
        if (!to || !content) {
            print(`${c.red}Usage: /w <username> <message>${c.reset}`);
            return;
        }
        if (sendWebAction({ action: "whisper", to, message: content })) {
            print(`${c.gray}[PM → ${to}] ${content}${c.reset}`);
        }
        return;
    }

    if (input.startsWith("/")) {
        print(`${c.red}Unknown command. Type /help for help.${c.reset}`);
        return;
    }

    if (!connected || !webSocket || webSocket.readyState !== 1) {
        print(`${c.red}[Error] Not connected to api.cfat.site.${c.reset}`);
        return;
    }
    try {
        webSocket.send(JSON.stringify({ type: "chat", text: input }));
    } catch (err) {
        handleConnectionDrop(connectionAttempt, err.message);
    }
    promptInput();
}

/* ─── Target File Auto-Sync Watcher ────────────────────────────── */

function setTargetFile(filepath, previousHash = "") {
    const disable = !filepath || ["off", "clear", "stop"].includes(filepath);
    const resolved = disable ? null : path.resolve(filepath);
    let hash = "";
    let watcher = null;
    if (resolved) {
        try {
            const stat = fs.statSync(resolved);
            if (!stat.isFile() || stat.size > MAX_FILE) throw Error("Choose a regular file up to 5 MiB");
            hash = previousHash || crypto.createHash("sha256").update(fs.readFileSync(resolved)).digest("hex");
            // Follow the pathname even when an editor replaces the file on save.
            watcher = () => {
                if (targetWatcher !== watcher) return;
                clearTimeout(targetDebounceTimer);
                targetDebounceTimer = setTimeout(handleTargetFileUpdate, 200);
            };
            fs.watchFile(resolved, { interval: 400 }, watcher);
        } catch (err) {
            print("[Target Error] " + err.message);
            return;
        }
    }
    if (targetWatcher) fs.unwatchFile(targetFilePath, targetWatcher);
    clearTimeout(targetDebounceTimer);
    clearTimeout(targetPendingUpdateTimer);
    targetPendingUpdateTimer = null;
    targetWatcher = watcher;
    targetFilePath = resolved;
    targetLastFileHash = hash;
    saveSession();
    print(resolved ? "[Target] Watching: " + resolved : "[Target] Auto-sync disabled.");
}

function handleTargetFileUpdate() {
    if (!targetFilePath || !connected || !connectionAttempt?.joined) return;
    clearTimeout(targetPendingUpdateTimer);
    targetPendingUpdateTimer = null;
    if (outgoingFile) {
        targetPendingUpdateTimer = setTimeout(handleTargetFileUpdate, 500);
        return;
    }
    try {
        const stat = fs.statSync(targetFilePath);
        if (!stat.isFile()) return;
        if (stat.size > MAX_FILE) return print("[Target] File exceeds 5 MiB. Save a smaller file to resume.");
        const raw = fs.readFileSync(targetFilePath);
        const hash = crypto.createHash("sha256").update(raw).digest("hex");
        if (hash === targetLastFileHash) return;
        sendWebFile(targetFilePath, stat, raw, hash);
    } catch (err) {
        if (["EBUSY", "EPERM", "EACCES"].includes(err.code)) {
            targetPendingUpdateTimer = setTimeout(handleTargetFileUpdate, 1000);
        }
    }
}

/* ─── File Sharing ──────────────────────────────────────────────── */

function sendFile(filepath) {
    if (!connected) {
        print(`${c.red}[Error] Not connected to server.${c.reset}`);
        return;
    }

    if (!fs.existsSync(filepath)) {
        print(`${c.red}Path not found: ${filepath}${c.reset}`);
        return;
    }

    let stat;
    try { stat = fs.statSync(filepath); }
    catch (err) { return print(err.message); }

    if (stat.isDirectory()) {
        print(`${c.red}Folder sharing is disabled. Only regular files can be sent.${c.reset}`);
        return;
    }

    if (!stat.isFile()) {
        print(`${c.red}Only regular files can be sent.${c.reset}`);
        return;
    }

    sendWebFile(filepath, stat);
}

function sendWebFile(filepath, stat, data, targetHash) {
    try {
        const filename = path.basename(filepath);
        if (stat.size > MAX_FILE) throw Error("File exceeds 5 MiB");
        const rawBuffer = data || fs.readFileSync(filepath);
        const deflated = zlib.deflateRawSync(rawBuffer);
        const useCompressed = deflated.length < rawBuffer.length;
        const payloadBuffer = useCompressed ? deflated : rawBuffer;
        const totalChunks = payloadBuffer.length > 0
            ? Math.ceil(payloadBuffer.length / WEB_FILE_SLICE)
            : 0;
        const transferId = crypto.randomBytes(4).toString("hex");

        const transfer = {
            backend: "web",
            id: transferId,
            filename,
            size: rawBuffer.length,
            targetHash,
            filepath,
            payloadBuffer,
            compressed: useCompressed,
            totalChunks,
            acceptedBy: new Set(),
            isTransmitting: false,
            timer: null,
        };

        outgoingTransfers.set(transferId, transfer);
        outgoingFile = transfer;

        offerFile(transfer);
    } catch (err) {
        print("Failed to prepare file transfer: " + err.message);
    }
}

function offerFile(transfer) {
    const { id, filename, size, compressed, totalChunks } = transfer;
    if (!sendWebAction({ action: "file_offer", id, filename, size, compressed: +compressed,
                         totalChunks, excludeSelf: true })) {
        handleConnectionDrop(connectionAttempt, "File offer failed");
        return;
    }
    print("Sending " + filename + " to room…");
    transfer.timer = setTimeout(() => transmitWebFile(transfer), 150);
}

function pauseTransfers(retrying) {
    for (const transfer of outgoingTransfers.values()) {
        clearTimeout(transfer.timer);
        transfer.isTransmitting = false;
    }
    for (const transfer of incomingTransfers.values()) clearTimeout(transfer.watchdogTimer);
    if (!retrying) {
        receipts.clear();
        outgoingTransfers.clear();
        recentOutgoingTransfers.clear();
        incomingTransfers.clear();
        outgoingFile = incomingFile = null;
    }
}

function resumeTransfers() {
    for (const transfer of outgoingTransfers.values()) {
        if (transfer.targetHash) {
            // Re-read the latest selected file after reconnecting.
            outgoingTransfers.delete(transfer.id);
            if (outgoingFile === transfer) outgoingFile = null;
        } else {
            offerFile(transfer);
        }
    }
    for (const transfer of incomingTransfers.values()) requestMissingChunks(transfer);
}

function transmitWebFile(transfer) {
    if (transfer.isTransmitting) return;
    transfer.isTransmitting = true;

    const payload = transfer.payloadBuffer;
    const totalChunks = transfer.totalChunks;
    let chunkIndex = 0;

    function sendNextChunk() {
        if (!connected || !outgoingTransfers.has(transfer.id)) return;

        if (chunkIndex >= totalChunks) {
            clearProgress();
            if (!sendWebAction({ action: "file_done", id: transfer.id, totalChunks, excludeSelf: true })) {
                handleConnectionDrop(connectionAttempt, "File completion interrupted");
                return;
            }
            print(`${c.green}✓ File sent: ${transfer.filename}${c.reset}`);
            scheduleOutgoingPruning(transfer.id);
            if (outgoingFile === transfer) outgoingFile = null;
            if (targetPendingUpdateTimer) {
                clearTimeout(targetPendingUpdateTimer);
                targetPendingUpdateTimer = null;
                setTimeout(handleTargetFileUpdate, 50);
            }
            return;
        }

        const start = chunkIndex * WEB_FILE_SLICE;
        const slice = payload.subarray(start, start + WEB_FILE_SLICE);

        if (!sendWebAction({
            action: "file_chunk",
            id: transfer.id,
            i: chunkIndex,
            index: chunkIndex,
            n: totalChunks,
            totalChunks,
            d: slice.toString("base64"),
            excludeSelf: true,
        })) {
            handleConnectionDrop(connectionAttempt, "File transfer interrupted");
            return;
        }

        chunkIndex++;
        const approxRawSent = Math.min(transfer.size, Math.round((chunkIndex / totalChunks) * transfer.size));
        drawProgress("Sending", approxRawSent, transfer.size);

        transfer.timer = setTimeout(sendNextChunk, WEB_CHUNK_PACE_MS);
    }

    sendNextChunk();
}

function scheduleOutgoingPruning(id) {
    const transfer = outgoingTransfers.get(id);
    if (transfer) {
        outgoingTransfers.delete(id);
        if (transfer.targetHash && transfer.filepath === targetFilePath) {
            targetLastFileHash = transfer.targetHash;
            saveSession();
        }
        recentOutgoingTransfers.set(id, transfer);
    }
    setTimeout(() => {
        outgoingTransfers.delete(id);
        recentOutgoingTransfers.delete(id);
    }, 120_000); // Retain in memory for 2 minutes for any chunk retry requests
}

function resetIncomingWatchdog(transfer) {
    if (transfer.watchdogTimer) clearTimeout(transfer.watchdogTimer);
    if (transfer.finalized) return;

    transfer.watchdogTimer = setTimeout(() => {
        if (!transfer.finalized && transfer.receivedChunks < transfer.totalChunks) {
            requestMissingChunks(transfer);
        }
    }, 2500);
}

function requestMissingChunks(transfer) {
    if (!transfer || transfer.finalized || !connected) return;
    transfer.retryCount = (transfer.retryCount || 0) + 1;
    if (transfer.retryCount > 5) {
        if (transfer.watchdogTimer) clearTimeout(transfer.watchdogTimer);
        clearProgress();
        reportReceipt(transfer.from, transfer.id, "failed", "Missing chunks");
        print(`${c.red}Transfer failed for ${transfer.filename}: connection timed out.${c.reset}`);
        incomingTransfers.delete(transfer.id);
        if (incomingFile === transfer) incomingFile = null;
        return;
    }

    const missing = [];
    for (let i = 0; i < transfer.totalChunks; i++) {
        if (transfer.chunks[i] === null) missing.push(i);
    }

    if (missing.length === 0) {
        finalizeIncomingTransfer(transfer);
        return;
    }

    print(`${c.yellow}Recovering ${missing.length} missing parts for ${transfer.filename} (retry ${transfer.retryCount})…${c.reset}`);
    sendWebAction({
        action: "file_request_chunks",
        to: transfer.from,
        id: transfer.id,
        missing: missing.slice(0, 50),
    });

    resetIncomingWatchdog(transfer);
}

function finalizeIncomingTransfer(transfer) {
    if (!transfer || transfer.finalized) return;
    transfer.finalized = true;
    if (transfer.watchdogTimer) clearTimeout(transfer.watchdogTimer);

    clearProgress();
    try {
        const combined = transfer.totalChunks > 0
            ? Buffer.concat(transfer.chunks.map((c) => c || Buffer.alloc(0)))
            : Buffer.alloc(0);
        const fileBuffer = transfer.compressed
            ? zlib.inflateRawSync(combined, { maxOutputLength: MAX_FILE })
            : combined;
        if (fileBuffer.length !== transfer.size) throw Error("Incomplete file");
        const digest = crypto.createHash("sha256").update(fileBuffer).digest("hex");
        if (transfer.sha256 && digest !== transfer.sha256) throw Error("Checksum mismatch");
        const targetMatches = targetFilePath && transfer.target === targetFilePath &&
            path.basename(targetFilePath).toLowerCase() === transfer.filename.toLowerCase();
        const savePath = targetMatches ? targetFilePath : safeFilename(transfer.filename);
        fs.writeFileSync(savePath, fileBuffer);
        if (targetMatches) {
            targetLastFileHash = digest;
            clearTimeout(targetDebounceTimer);
            saveSession();
        }
        reportReceipt(transfer.from, transfer.id, targetMatches ? "target" : "saved");
        print(`${c.green}✓ File saved: ${savePath} (${humanSize(fileBuffer.length)})${c.reset}`);
    } catch (err) {
        reportReceipt(transfer.from, transfer.id, "failed", err.code || "Invalid or incomplete data");
        print(`${c.red}Failed to save incoming file: ${err.message}${c.reset}`);
    } finally {
        incomingTransfers.delete(transfer.id);
        if (incomingFile === transfer) incomingFile = null;
    }
}

function cleanupUserTransfers(peerName) {
    for (const [id, t] of incomingTransfers.entries()) {
        if (t.from.toLowerCase() === peerName.toLowerCase() && !t.finalized) {
            clearProgress();
            if (t.watchdogTimer) clearTimeout(t.watchdogTimer);
            print(`${c.red}Transfer interrupted: ${peerName} left the room.${c.reset}`);
            incomingTransfers.delete(id);
            if (incomingFile === t) incomingFile = null;
        }
    }
    for (const [id, t] of outgoingTransfers.entries()) {
        if (t.acceptedBy && typeof t.acceptedBy.delete === "function") {
            t.acceptedBy.delete(peerName);
        }
    }
}

/* ─── Progress Bar & Directory Helpers ─────────────────────────── */

function drawProgress(label, current, total) {
    if (!process.stdout.isTTY) return;
    const pct = total > 0 ? Math.min(100, Math.round((current / total) * 100)) : 100;
    const filled = Math.round((pct / 100) * BAR_WIDTH);
    const bar = "█".repeat(filled) + "░".repeat(BAR_WIDTH - filled);
    readline.clearLine(process.stdout, 0);
    readline.cursorTo(process.stdout, 0);
    process.stdout.write(
        `${c.cyan}${label}: [${bar}] ${pct}% (${humanSize(current)}/${humanSize(total)})${c.reset}`
    );
}

function clearProgress() {
    if (process.stdout.isTTY) {
        readline.clearLine(process.stdout, 0);
        readline.cursorTo(process.stdout, 0);
    }
}

function startConnectProgress(label) {
    if (!process.stdout.isTTY) return;
    connectProgress = 0;
    if (connectTimer) clearInterval(connectTimer);
    connectTimer = setInterval(() => {
        if (connectProgress < CONNECT_MAX) {
            connectProgress++;
            const filled = Math.round((connectProgress / 100) * BAR_WIDTH);
            const bar = "█".repeat(filled) + "░".repeat(BAR_WIDTH - filled);
            readline.clearLine(process.stdout, 0);
            readline.cursorTo(process.stdout, 0);
            process.stdout.write(`${c.cyan}${label} [${bar}] ${connectProgress}%${c.reset}`);
        }
    }, CONNECT_STEP);
}

function finishConnectProgress() {
    if (!connectTimer) return;
    clearInterval(connectTimer);
    connectTimer = null;
    clearProgress();
}

function printUserList() {
    const users = Array.from(roomUsers);
    print(
        `${c.bold}Online in ${room} (${users.length}):${c.reset} ` +
        users.map((u) => (u.toLowerCase() === username.toLowerCase() ? `${c.green}${u} (you)${c.reset}` : u)).join("  ")
    );
}

function print(text) {
    if (process.stdout.isTTY) {
        readline.clearLine(process.stdout, 0);
        readline.cursorTo(process.stdout, 0);
    }
    console.log(text);
    promptInput(true);
}

function humanSize(bytes) {
    if (bytes < 1024)    return `${bytes} B`;
    if (bytes < 1048576) return `${(bytes / 1024).toFixed(1)} KB`;
    return `${(bytes / 1048576).toFixed(1)} MB`;
}

function showCurrentDirectory() {
    print(`${c.bold}Current directory:${c.reset} ${process.cwd()}`);
}

function listCurrentDirectory() {
    try {
        const cwd = process.cwd();
        const entries = fs.readdirSync(cwd, { withFileTypes: true })
            .sort((a, b) => {
                if (a.isDirectory() && !b.isDirectory()) return -1;
                if (!a.isDirectory() && b.isDirectory()) return 1;
                return a.name.localeCompare(b.name);
            });

        if (entries.length === 0) {
            print(`${c.gray}Current directory is empty: ${cwd}${c.reset}`);
            return;
        }

        const lines = entries.map((entry) => {
            const fullPath = path.join(cwd, entry.name);
            const stat = fs.statSync(fullPath);
            if (entry.isDirectory()) {
                return `  ${c.cyan}[DIR]${c.reset}  ${entry.name}`;
            }
            return `  [FILE] ${entry.name} ${c.gray}(${humanSize(stat.size)})${c.reset}`;
        });

        print(
            `${c.bold}Current directory:${c.reset} ${cwd}\n` +
            lines.join("\n")
        );
    } catch (err) {
        print(`${c.red}Failed to list current directory: ${err.message}${c.reset}`);
    }
}

function safeFilename(name) {
    const clean = path.basename(String(name || "file").replace(/[/\\]/g, "_"));
    return clean || "file";
}
