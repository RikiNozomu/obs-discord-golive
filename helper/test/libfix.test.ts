import assert from "node:assert/strict";
import { test } from "node:test";

import { BaseMediaConnection } from "@dank074/discord-video-stream";
import Davey from "@snazzah/davey";

import { Client } from "@lng2004/discord.js-selfbot-v13";

import { applyLibraryFixes, ignoreChatMessages } from "../src/libfix.ts";

const logs: string[] = [];
applyLibraryFixes(BaseMediaConnection, (m) => logs.push(m));

/** A real library connection with a scripted DAVE session and captured sends. */
function setup(session: Record<string, unknown> = {}) {
	const calls: string[] = [];
	const record =
		(name: string, result?: unknown) =>
		(...args: unknown[]) => {
			calls.push(`${name}(${args.filter((a) => !Buffer.isBuffer(a)).join(",")})`);
			return result;
		};
	// biome-ignore lint/suspicious/noExplicitAny: test access to library internals
	const conn = new (BaseMediaConnection as any)({}, "guild", "me", "channel", () => {});
	conn._connectedUsers.add("viewer");
	conn._daveSession = {
		protocolVersion: 1,
		processCommit: record("processCommit", true),
		processWelcome: record("processWelcome"),
		prepareTransition: record("prepareTransition"),
		executeTransition: record("executeTransition", true),
		getUserIds: () => ["me", "viewer"],
		reset: record("reset"),
		setPassthroughMode: () => {},
		...session,
	};
	conn.sendOpcode = (op: number) => calls.push(`send(${op})`);
	return { conn, calls };
}

function binary(op: number, transitionId: number): Buffer {
	const msg = Buffer.alloc(8);
	msg.writeUInt16BE(1, 0);
	msg.writeUInt8(op, 2);
	msg.writeUInt16BE(transitionId, 3);
	return msg;
}

test("a commit prepares the transition, reports ready, and executes only on op 22", () => {
	const { conn, calls } = setup();
	conn.handleBinaryMessages(binary(29, 5));
	assert.deepEqual(calls, ["processCommit()", "prepareTransition(5,1)", "send(23)"]);
	conn.executePendingTransition(5);
	assert.equal(calls.at(-1), "executeTransition(5)");
});

test("an ignored commit changes nothing", () => {
	const { conn, calls } = setup({ processCommit: () => false });
	conn.handleBinaryMessages(binary(29, 5));
	assert.deepEqual(calls, []);
});

test("a welcome is checked against the known users plus this account", () => {
	const { conn, calls } = setup();
	conn.handleBinaryMessages(binary(30, 6));
	assert.deepEqual(calls, ["processWelcome(viewer,me)", "prepareTransition(6,1)", "send(23)"]);
});

test("a bad welcome is reported to Discord instead of crashing", () => {
	const { conn, calls } = setup({
		processWelcome: () => {
			throw new Error("bad");
		},
	});
	conn.handleBinaryMessages(binary(30, 6));
	assert.deepEqual(calls, ["send(31)", "reset()"]);
});

test("op 21 prepares the session before the library answers it", () => {
	const { conn, calls } = setup();
	const listeners: ((e: { data: unknown }) => void)[] = [];
	conn.ws = { addEventListener: (_: string, fn: (e: { data: unknown }) => void) => listeners.push(fn) };
	conn.setupEvents();
	const data = JSON.stringify({ op: 21, d: { transition_id: 7, protocol_version: 1 } });
	for (const fn of listeners) fn({ data });
	assert.deepEqual(calls, ["prepareTransition(7,1)", "send(23)"]);
});

test("the RTX SSRC is in the video description once READY arrived", () => {
	const { conn } = setup();
	conn.handleReady({ ip: "1.2.3.4", port: 1, ssrc: 10, modes: [], streams: [{ ssrc: 11, rtx_ssrc: 12 }] });
	assert.match(conn._webRtcWrapper._videoDef.generateSdp("\n", "0.0.0.0", 9), /ssrc-group:FID 11 12/);
});

test("a stopped connection does not reconnect", () => {
	const { conn } = setup();
	conn.status.hasSession = conn.status.hasToken = true;
	conn.server = "127.0.0.1:9";
	conn._closed = true;
	conn.start();
	assert.equal(conn.ws, null);
});

test("the installed davey has the 0.2 API the fixes call", () => {
	const session = new Davey.DAVESession(Davey.DAVE_PROTOCOL_VERSION, "1", "2");
	assert.equal(typeof session.prepareTransition, "function");
	assert.equal(typeof session.executeTransition, "function");
	assert.equal(session.canEncrypt, false);
});

test("chat messages never reach the library's parser, other packets do", () => {
	const client = new Client();
	// biome-ignore lint/suspicious/noExplicitAny: test access to library internals
	const ws = client.ws as any;
	const seen: string[] = [];
	ws.handlePacket = (packet?: { t?: string }) => {
		seen.push(packet?.t ?? "drain");
		return true;
	};
	ignoreChatMessages(client);
	ws.handlePacket({ t: "MESSAGE_UPDATE", d: { components: [{ type: 17, components: [{ type: 99 }] }] } });
	ws.handlePacket({ t: "VOICE_STATE_UPDATE" });
	ws.handlePacket();
	assert.deepEqual(seen, ["VOICE_STATE_UPDATE", "drain"]);
	client.destroy();
});
