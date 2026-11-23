import { E_IO, E_NOSYS } from "@/common/utils/FsError.js";

const DRIVE_OP = { OPEN: 0, READ: 1, WRITE: 2, CLOSE: 3, STAT: 4, READDIR: 5, UNLINK: 6, RENAME: 7, TRUNCATE: 8 };

const statusOf = (error) => {
    if (typeof error === "number") return error;
    return typeof error?.code === "number" ? error.code : E_IO;
};

const run = async (provider, request) => {
    switch (request.op) {
        case DRIVE_OP.OPEN: {
            const opened = await provider.open(request.path, request.flags, request.disposition, request.directory);
            return { handle: opened.handle, entry: opened };
        }
        case DRIVE_OP.READ: {
            const result = await provider.read(request.handle, request.offset, request.length);
            const data = result?.data || new ArrayBuffer(0);
            return { data: data instanceof Uint8Array ? data : new Uint8Array(data) };
        }
        case DRIVE_OP.WRITE: {
            const result = await provider.write(request.handle, request.offset, request.data);
            return { written: typeof result?.bytesWritten === "number" ? result.bytesWritten : request.data.length };
        }
        case DRIVE_OP.CLOSE:
            await provider.close(request.handle);
            return {};
        case DRIVE_OP.STAT:
            return { entry: await provider.stat(request.path) };
        case DRIVE_OP.READDIR:
            return { entries: (await provider.readdir(request.handle, request.offset, request.length) || []).slice(0, request.length) };
        case DRIVE_OP.UNLINK:
            await provider.unlink(request.handle, request.directory);
            return {};
        case DRIVE_OP.RENAME:
            await provider.rename(request.handle, request.path);
            return {};
        case DRIVE_OP.TRUNCATE:
            await provider.truncate(request.handle, request.offset);
            return {};
        default:
            throw E_NOSYS;
    }
};

export const attachDrive = (client, provider) => {
    client.callbacks.onDriveRequest = async (request) => {
        let response;
        try {
            response = { status: 0, ...await run(provider, request) };
        } catch (error) {
            response = { status: statusOf(error) };
        }
        client.sendDriveResponse({ id: request.id, ...response });
    };
    return () => client.callbacks.onDriveRequest = null;
};

const WRITE_CHUNK = 256 * 1024;

export const writeFileToDrive = async (provider, file) => {
    const opened = await provider.open("\\" + file.name, 2, "overwrite-or-create", false);
    try {
        for (let offset = 0; offset < file.size; offset += WRITE_CHUNK) {
            const chunk = new Uint8Array(await file.slice(offset, offset + WRITE_CHUNK).arrayBuffer());
            await provider.write(opened.handle, offset, chunk);
        }
    } finally {
        await provider.close(opened.handle);
    }
};
