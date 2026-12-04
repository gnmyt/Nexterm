const crypto = require("node:crypto");
const net = require("node:net");
const { setTimeout: sleep } = require("node:timers/promises");
const selfsigned = require("selfsigned");
const Credential = require("../models/Credential");
const logger = require("../utils/logger");
const { engineFetch } = require("./engineFetch");
const { resolveCredentials } = require("./displayParams");

const STALE_PAIRING = /^Not (paired|allowed)/;
const PERM_NEEDED = 0x800 | 0x1000 | 0x1000000 | 0x2000000 | 0x4000000;

const portOf = (cfg) => Number(cfg.port) || 47989;

const hostOf = (cfg) => net.isIPv6(cfg.ip) ? `[${cfg.ip}]` : cfg.ip;

const webApi = (cfg, login) => {
    const credentials = Buffer.from(`${login.username}:${login.password}`).toString("base64");
    let auth = { Authorization: `Basic ${credentials}` };
    const request = (method, path, body) => engineFetch(`https://${hostOf(cfg)}:${portOf(cfg) + 1}/api/${path}`, {
        method, headers: { "Content-Type": "application/json", ...auth }, body: body && JSON.stringify(body), timeout: 10000, engineId: cfg.engineId,
    });

    return async (method, path, body) => {
        let response = await request(method, path, body);
        if (response.status === 401 && !response.headers["www-authenticate"]) {
            const cookie = /auth=[^;,\s]+/.exec((await request("POST", "login", login)).headers["set-cookie"]);
            if (cookie) {
                auth = { Cookie: cookie[0] };
                response = await request(method, path, body);
            }
        }
        if (response.status === 401) throw new Error("Authentication failed");
        return response.ok ? response.json() : {};
    };
};

const submitPin = async (api, pin, name, isDone) => {
    while (!isDone()) {
        const { pairings } = await api("GET", "pin");
        const pairing = pairings?.at(-1);
        if (!pairings || pairing) {
            const { status } = await api("POST", "pin", { pairing_id: pairing?.id, pin, name });
            if (status === true) return;
        }
        await sleep(300);
    }
};

const grantClient = async (api, name) => {
    const { named_certs: clients = [] } = await api("GET", "clients/list");
    const client = clients.findLast((item) => item.name === name);
    if (client?.perm !== undefined && (client.perm & PERM_NEEDED) !== PERM_NEEDED) {
        const { connected, ...rest } = client;
        await api("POST", "clients/update", { ...rest, perm: client.perm | PERM_NEEDED });
    }
};

const sha256 = (...parts) => crypto.createHash("sha256").update(Buffer.concat(parts)).digest();

const signatureOf = (cert) => cert.raw.subarray(-cert.publicKey.asymmetricKeyDetails.modulusLength / 8);

const aes = (create, key, data) => {
    const cipher = create("aes-128-ecb", key, null).setAutoPadding(false);
    return Buffer.concat([cipher.update(data), cipher.final()]);
};

const exchangeCertificates = async (cfg, pin) => {
    const step = async (parameter, value, answer) => {
        const url = `http://${hostOf(cfg)}:${portOf(cfg)}/pair?uniqueid=0123456789ABCDEF&devicename=Nexterm&updateState=1&${parameter}=${value.toString("hex")}`;
        const { body } = await engineFetch(url, { engineId: cfg.engineId });
        if (!body.includes("<paired>1</paired>")) throw new Error("Pairing failed");
        return Buffer.from(new RegExp(`<${answer}>([^<]*)`).exec(body)?.[1] || "", "hex");
    };

    const client = await selfsigned.generate([{ name: "commonName", value: "NVIDIA GameStream Client" }],
        { keySize: 2048, days: 7300, algorithm: "sha256" });
    const salt = crypto.randomBytes(16);
    const key = sha256(salt, Buffer.from(pin)).subarray(0, 16);
    const serverCert = new crypto.X509Certificate(
        await step(`phrase=getservercert&salt=${salt.toString("hex")}&clientcert`, Buffer.from(client.cert), "plaincert"));

    const challenge = crypto.randomBytes(16);
    const response = aes(crypto.createDecipheriv, key, await step("clientchallenge", aes(crypto.createCipheriv, key, challenge), "challengeresponse"));
    const secret = crypto.randomBytes(16);
    const hash = sha256(response.subarray(32, 48), signatureOf(new crypto.X509Certificate(client.cert)), secret);
    const pairing = await step("serverchallengeresp", aes(crypto.createCipheriv, key, hash), "pairingsecret");

    const serverSecret = pairing.subarray(0, 16);
    if (!crypto.verify("sha256", serverSecret, serverCert.publicKey, pairing.subarray(16))
        || !sha256(challenge, signatureOf(serverCert), serverSecret).equals(response.subarray(0, 32)))
        throw new Error("Pairing failed");

    await step("clientpairingsecret", Buffer.concat([secret, crypto.sign("sha256", secret, client.private)]), "paired");
    return { client_cert: client.cert, client_key: client.private, server_cert: serverCert.toString() };
};

const pair = async (entry, cfg, identity) => {
    const credentials = identity && await resolveCredentials(identity);
    const login = { username: identity?.username || credentials?.username, password: credentials?.password };
    if (!login.username || !login.password) throw new Error("Authentication failed");

    const api = webApi(cfg, login);
    await api("GET", "clients/list");

    const pin = String(crypto.randomInt(0, 10000)).padStart(4, "0");
    const name = `Nexterm (${entry.name})`;
    let done = false;
    const exchange = exchangeCertificates(cfg, pin).finally(() => { done = true; });
    const [certificates] = await Promise.all([exchange, submitPin(api, pin, name, () => done)]);

    await Credential.create({ entryId: entry.id, type: "moonlight", secret: JSON.stringify(certificates) });
    await grantClient(api, name);
    logger.info("Moonlight entry paired", { entryId: entry.id, host: cfg.ip });
    return certificates;
};

const pairedCertificates = async (entry, cfg, identity) => {
    const credential = await Credential.findOne({ where: { entryId: entry.id, type: "moonlight" } });
    return credential ? JSON.parse(credential.secret) : pair(entry, cfg, identity);
};

const buildMoonlightParams = async (entry, cfg, identity) => ({
    hostname: cfg.ip,
    port: String(portOf(cfg)),
    ...await pairedCertificates(entry, cfg, identity),
    ...(cfg.streamApp && { app: cfg.streamApp }),
    ...(cfg.keyboardLayout && { "server-layout": cfg.keyboardLayout }),
});

const openMoonlightSession = async (entry, cfg, identity, params, open) => {
    try {
        return await open();
    } catch (error) {
        if (!STALE_PAIRING.test(error.message)) throw error;
        logger.info("Moonlight pairing is no longer valid; pairing again", { entryId: entry.id, reason: error.message });
        await Credential.destroy({ where: { entryId: entry.id, type: "moonlight" } });
        Object.assign(params, await pairedCertificates(entry, cfg, identity));
        return open();
    }
};

module.exports = { buildMoonlightParams, openMoonlightSession };
