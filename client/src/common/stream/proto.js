import { Builder, ByteBuffer } from "flatbuffers";
import {
    BrowserCommand, BrowserEvent, Button, ClientMessage, ClientPayload, Clipboard, ClockSync, ClockSyncReply, CursorShape,
    DriveEntry, DriveRequest, DriveResponse, Hello, KeyframeRequest, Monitors, Resize, SelectMonitor, ServerMessage,
    ServerPayload, StreamEvent, VideoConfig, ViewerState, Visibility,
} from "./generated/stream_generated.js";
import { FRAME, frame } from "./wire.js";

const finish = (builder, type, offset) => {
    builder.finish(ClientMessage.createClientMessage(builder, type, offset));
    return frame(FRAME.CONTROL, builder.asUint8Array());
};

const CODEC_NAMES = ["h264"];

export const encodeHello = ({ width, height, scale, audio, drive, patch }) => {
    const builder = new Builder(64);
    return finish(builder, ClientPayload.Hello, Hello.createHello(builder, width, height, scale, audio, drive, patch));
};

export const encodeButton = (button, pressed, x, y, monitor, time) => {
    const builder = new Builder(48);
    return finish(builder, ClientPayload.Button, Button.createButton(builder, monitor, button, pressed, x, y, time >>> 0));
};

export const encodeResize = (width, height, scale = 100, monitor = 0) => {
    const builder = new Builder(48);
    return finish(builder, ClientPayload.Resize, Resize.createResize(builder, monitor, width, height, scale));
};

export const encodeSelectMonitor = (monitor) => {
    const builder = new Builder(32);
    return finish(builder, ClientPayload.SelectMonitor, SelectMonitor.createSelectMonitor(builder, monitor));
};

export const encodeClockSync = (clientTime) => {
    const builder = new Builder(48);
    return finish(builder, ClientPayload.ClockSync, ClockSync.createClockSync(builder, clientTime));
};

export const encodeKeyframeRequest = (monitor = 0) => {
    const builder = new Builder(32);
    return finish(builder, ClientPayload.KeyframeRequest, KeyframeRequest.createKeyframeRequest(builder, monitor));
};

export const encodeVisibility = (visible) => {
    const builder = new Builder(32);
    return finish(builder, ClientPayload.Visibility, Visibility.createVisibility(builder, visible));
};

export const encodeBrowserCommand = (command) => {
    const builder = new Builder(64 + command.length);
    const text = builder.createString(command);
    return finish(builder, ClientPayload.BrowserCommand, BrowserCommand.createBrowserCommand(builder, text));
};

const TEXT_ENCODER = new TextEncoder();
const TEXT_DECODER = new TextDecoder();

export const encodeClipboard = (text) => {
    const bytes = TEXT_ENCODER.encode(text);
    const builder = new Builder(64 + bytes.length);
    const data = Clipboard.createDataVector(builder, bytes);
    const mime = builder.createString("text/plain");
    return finish(builder, ClientPayload.Clipboard, Clipboard.createClipboard(builder, mime, data));
};

const createDriveEntry = (builder, entry) => {
    const name = builder.createString(entry.name || "");
    return DriveEntry.createDriveEntry(builder, name, BigInt(Math.round(entry.size || 0)), entry.attributes || 0,
        BigInt(Math.round(entry.ctime || 0)), BigInt(Math.round(entry.mtime || 0)), BigInt(Math.round(entry.atime || 0)));
};

export const encodeDriveResponse = ({ id, status = 0, handle = 0, entry = null, data = null, written = 0, entries = null }) => {
    const builder = new Builder(256 + (data?.length || 0));
    const entryOffset = entry ? createDriveEntry(builder, entry) : 0;
    const dataOffset = data ? DriveResponse.createDataVector(builder, data) : 0;
    const entriesOffset = entries
        ? DriveResponse.createEntriesVector(builder, entries.map((item) => createDriveEntry(builder, item))) : 0;
    DriveResponse.startDriveResponse(builder);
    DriveResponse.addId(builder, id);
    DriveResponse.addStatus(builder, status);
    DriveResponse.addHandle(builder, handle);
    if (entryOffset) DriveResponse.addEntry(builder, entryOffset);
    if (dataOffset) DriveResponse.addData(builder, dataOffset);
    DriveResponse.addWritten(builder, written);
    if (entriesOffset) DriveResponse.addEntries(builder, entriesOffset);
    return finish(builder, ClientPayload.DriveResponse, DriveResponse.endDriveResponse(builder));
};

export const decodeServerMessage = (body) => {
    const message = ServerMessage.getRootAsServerMessage(new ByteBuffer(body));
    switch (message.payloadType()) {
        case ServerPayload.VideoConfig: {
            const c = message.payload(new VideoConfig());
            return {
                type: "config", monitor: c.monitor(), codec: c.codecString(), codecName: CODEC_NAMES[c.codec()] || "h264",
                width: c.width(), height: c.height(), encoder: c.encoder(),
            };
        }
        case ServerPayload.CursorShape: {
            const c = message.payload(new CursorShape());
            return { type: "cursor", width: c.width(), height: c.height(), hotX: c.hotX(), hotY: c.hotY(), rgba: c.rgbaArray() };
        }
        case ServerPayload.ViewerState: {
            const s = message.payload(new ViewerState());
            return { type: "state", canWrite: s.canWrite(), active: s.active(), viewers: s.viewers() };
        }
        case ServerPayload.ClockSyncReply: {
            const r = message.payload(new ClockSyncReply());
            return { type: "clock", clientTime: r.clientTime(), engineTime: r.engineTime() };
        }
        case ServerPayload.StreamEvent: {
            const e = message.payload(new StreamEvent());
            return { type: "event", kind: e.kind(), code: e.code(), message: e.message() || "" };
        }
        case ServerPayload.BrowserEvent:
            return { type: "browser", json: message.payload(new BrowserEvent()).json() || "" };
        case ServerPayload.Clipboard: {
            const c = message.payload(new Clipboard());
            return { type: "clipboard", mime: c.mime() || "text/plain", text: TEXT_DECODER.decode(c.dataArray() || new Uint8Array()) };
        }
        case ServerPayload.Monitors: {
            const m = message.payload(new Monitors());
            return { type: "monitors", count: m.count(), max: m.max() };
        }
        case ServerPayload.DriveRequest: {
            const r = message.payload(new DriveRequest());
            return {
                type: "driveRequest", id: r.id(), op: r.op(), path: r.path() || "", handle: r.handle(),
                offset: Number(r.offset()), length: r.length(), flags: r.flags(), disposition: r.disposition() || "open",
                directory: r.directory(), data: r.dataArray() || new Uint8Array(),
            };
        }
        case ServerPayload.ClipboardAck:
            return { type: "clipboardAck" };
        default:
            return { type: "unknown" };
    }
};
