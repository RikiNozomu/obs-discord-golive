/*
 * Fixes for @dank074/discord-video-stream 7.0.0, applied to its connection
 * class at startup. Upstream has not released them, so they live here; drop
 * each one when a library release contains it.
 *
 * 1. DAVE (end-to-end encryption): the library targets @snazzah/davey 0.1.x,
 *    which loses the welcome of a viewer who joins while other joins/leaves
 *    are pending and switches keys too early. That viewer never gets a key and
 *    cannot watch. package.json overrides davey to 0.2.x; its API needs the
 *    prepareTransition/executeTransition calls made below (davey wiki,
 *    "Migrating to 0.2.0").
 * 2. RTX: retransmissions must go out in RFC 4588 form on the RTX SSRC that
 *    was announced to Discord. node-datachannel (overridden to 0.33.2-20260921)
 *    does that once it knows the RTX SSRC, which has to be set before the
 *    WebRTC connection is created.
 * 3. After stop() the library re-opened the voice websocket in a loop, which
 *    kept the helper alive until the plugin killed it.
 */

const OP_PREPARE_TRANSITION = 21;
const OP_TRANSITION_READY = 23;
const BIN_PROPOSALS = 27;
const BIN_COMMIT_WELCOME = 28;
const BIN_ANNOUNCE_COMMIT = 29;
const BIN_WELCOME = 30;

/** The davey 0.2 session calls used here. */
export interface DaveSession {
	readonly protocolVersion: number;
	readonly canEncrypt: boolean;
	setExternalSender(data: Buffer): void;
	processProposals(op: number, proposals: Buffer, userIds: string[]): { commit?: Buffer; welcome?: Buffer };
	processCommit(commit: Buffer): boolean;
	processWelcome(welcome: Buffer, userIds: string[]): void;
	prepareTransition(transitionId: number, protocolVersion: number): void;
	executeTransition(transitionId: number): boolean;
	getUserIds(): string[];
}

/** The parts of the library's BaseMediaConnection that the fixes touch. */
export interface Conn {
	botId: string;
	ws: { addEventListener(type: "message", fn: (e: { data: unknown }) => void): void } | null;
	_closed: boolean;
	_daveSession?: DaveSession;
	_connectedUsers: Set<string>;
	_davePendingTransitions: Map<number, number>;
	_webRtcParams: { videoSsrc: number; rtxSsrc: number } | null;
	_webRtcWrapper: { _videoDef: { addRtxSSRC(ssrc: number, rtxSsrc: number): void } };
	start(): void;
	setupEvents(): void;
	handleReady(d: unknown): void;
	handleBinaryMessages(msg: Buffer): void;
	executePendingTransition(transitionId: number): void;
	processInvalidCommit(transitionId: number): void;
	sendOpcode(code: number, data: unknown): void;
	sendOpcodeBinary(code: number, data: Buffer): void;
}

const METHODS = [
	"start",
	"setupEvents",
	"handleReady",
	"handleBinaryMessages",
	"executePendingTransition",
	"processInvalidCommit",
	"sendOpcode",
	"sendOpcodeBinary",
] as const;

function message(err: unknown): string {
	return err instanceof Error ? err.message : String(err);
}

/** Commit or welcome accepted: get the new key ready and tell Discord. */
function prepared(conn: Conn, dave: DaveSession, transitionId: number): void {
	dave.prepareTransition(transitionId, dave.protocolVersion);
	if (transitionId) {
		conn._davePendingTransitions.set(transitionId, dave.protocolVersion);
		conn.sendOpcode(OP_TRANSITION_READY, { transition_id: transitionId });
	}
}

let applied = false;

/** Patch the library's BaseMediaConnection class. `log` gets one line per encryption change. */
export function applyLibraryFixes(connClass: { prototype: unknown }, log: (msg: string) => void): void {
	if (applied) return;
	const proto = connClass.prototype as Conn;
	for (const name of METHODS) {
		if (typeof proto[name] !== "function") {
			throw new Error(`discord-video-stream changed (no ${name}); update helper/src/libfix.ts`);
		}
	}
	applied = true;

	const original = {
		start: proto.start,
		setupEvents: proto.setupEvents,
		handleReady: proto.handleReady,
		handleBinaryMessages: proto.handleBinaryMessages,
		executePendingTransition: proto.executePendingTransition,
	};

	// 3. stop() closes the websocket; that close must not reconnect.
	proto.start = function (this: Conn): void {
		if (!this._closed) original.start.call(this);
	};

	// 2. The RTX SSRC is known from READY on, just before the WebRTC connection is made.
	proto.handleReady = function (this: Conn, d: unknown): void {
		original.handleReady.call(this, d);
		if (this._webRtcParams?.rtxSsrc) {
			this._webRtcWrapper._videoDef.addRtxSSRC(this._webRtcParams.videoSsrc, this._webRtcParams.rtxSsrc);
		}
	};

	// 1. Discord announces a transition (op 21): davey must prepare it before the
	// library's own listener, added by the original setupEvents, acts on it.
	proto.setupEvents = function (this: Conn): void {
		this.ws?.addEventListener("message", (e) => {
			if (typeof e.data !== "string") return;
			let op: unknown;
			let d: { transition_id: number; protocol_version: number };
			try {
				({ op, d } = JSON.parse(e.data));
			} catch {
				return;
			}
			if (op !== OP_PREPARE_TRANSITION) return;
			try {
				this._daveSession?.prepareTransition(d.transition_id, d.protocol_version);
			} catch (err) {
				log(`encryption: could not prepare transition ${d.transition_id}: ${message(err)}`);
			}
		});
		original.setupEvents.call(this);
	};

	proto.executePendingTransition = function (this: Conn, transitionId: number): void {
		original.executePendingTransition.call(this, transitionId);
		if (transitionId === 0) return; // davey executes transition 0 while preparing it
		try {
			this._daveSession?.executeTransition(transitionId);
		} catch (err) {
			log(`encryption: could not execute transition ${transitionId}: ${message(err)}`);
		}
	};

	proto.handleBinaryMessages = function (this: Conn, msg: Buffer): void {
		const op = msg.readUInt8(2);
		const dave = this._daveSession;
		if (!dave || (op !== BIN_PROPOSALS && op !== BIN_ANNOUNCE_COMMIT && op !== BIN_WELCOME)) {
			original.handleBinaryMessages.call(this, msg);
			return;
		}
		(this as unknown as { _sequenceNumber: number })._sequenceNumber = msg.readUInt16BE(0);

		if (op === BIN_PROPOSALS) {
			// A proposal that davey refuses must not take the helper down with it.
			try {
				const { commit, welcome } = dave.processProposals(msg.readUInt8(3), msg.subarray(4), [
					...this._connectedUsers,
				]);
				if (commit) {
					this.sendOpcodeBinary(BIN_COMMIT_WELCOME, welcome ? Buffer.concat([commit, welcome]) : commit);
				}
			} catch (err) {
				log(`encryption: proposals refused: ${message(err)}`);
			}
			return;
		}

		const transitionId = msg.readUInt16BE(3);
		const what = op === BIN_WELCOME ? "welcome" : "commit";
		try {
			if (op === BIN_WELCOME) {
				dave.processWelcome(msg.subarray(5), [...this._connectedUsers, this.botId]);
			} else if (!dave.processCommit(msg.subarray(5))) {
				return; // not for us (no group yet); Discord ignores it too
			}
			prepared(this, dave, transitionId);
			log(`encryption: ${what} accepted, ${dave.getUserIds().length} members (transition ${transitionId})`);
		} catch (err) {
			log(`encryption: ${what} rejected, rejoining the group: ${message(err)}`);
			this.processInvalidCommit(transitionId);
		}
	};
}

/**
 * 4. discord.js-selfbot throws while parsing a chat message that holds a
 *    component type it does not know, inside its gateway handler, so the whole
 *    helper died and the stream dropped every few seconds in a busy server.
 *    The helper never reads chat: drop message packets before they are parsed.
 */
export function ignoreChatMessages(client: { ws: unknown }): void {
	const ws = client.ws as { handlePacket(packet?: { t?: string }, shard?: unknown): boolean };
	if (typeof ws.handlePacket !== "function") {
		throw new Error("discord.js-selfbot changed (no ws.handlePacket); update helper/src/libfix.ts");
	}
	const handle = ws.handlePacket;
	ws.handlePacket = function (packet, shard) {
		return packet?.t?.startsWith("MESSAGE_") ? false : handle.call(this, packet, shard);
	};
}
