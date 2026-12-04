const Joi = require("joi");
const { createIdentityValidation, updateIdentityValidation } = require("./identity");

const identityId = (item) => typeof item === "number" ? item : item.id;
const identities = Joi.array().items(
    Joi.number().integer(),
    createIdentityValidation.keys({ global: Joi.boolean() }),
    updateIdentityValidation.keys({ id: Joi.number().integer().required(), global: Joi.boolean() }),
).unique((a, b) => identityId(a) !== undefined && identityId(a) === identityId(b)).optional();

const configValidation = Joi.object({
    protocol: Joi.string().valid("ssh", "telnet", "rdp", "vnc", "sftp", "ftp", "ftps", "demo", "moonlight", "rustdesk").optional(),
    ip: Joi.string().optional(),
    port: Joi.alternatives().try(Joi.string(), Joi.number()).optional(),
    keyboardLayout: Joi.string().optional(),
    monitoringEnabled: Joi.boolean().optional(),
    nodeName: Joi.string().optional(),
    vmid: Joi.alternatives().try(Joi.string(), Joi.number()).optional(),
    rdpSecurity: Joi.string().valid("any", "nla", "tls", "rdp", "vmconnect").allow("").optional(),
    jumpHosts: Joi.array().items(Joi.number()).optional(),
    macAddress: Joi.string().pattern(/^([0-9A-Fa-f]{2}[:-]){5}([0-9A-Fa-f]{2})$/).allow("").optional(),
    wakeOnLanEnabled: Joi.boolean().optional(),
    wolBroadcastAddress: Joi.string().ip({ version: ['ipv4'] }).allow("").optional(),
}).unknown(true);

module.exports.createServerValidation = Joi.object({
    name: Joi.string().required(),
    folderId: Joi.number().allow(null).optional(),
    organizationId: Joi.number().allow(null).optional(),
    icon: Joi.string().optional(),
    type: Joi.string().valid("server").optional().default("server"),
    renderer: Joi.string().optional(),
    identities,
    config: configValidation.fork(["protocol"], (schema) => schema.required()).required()
});

module.exports.updateServerValidation = Joi.object({
    name: Joi.string().optional(),
    icon: Joi.string().optional(),
    type: Joi.string().valid("server", "pve-shell", "pve-lxc", "pve-qemu").optional(),
    renderer: Joi.string().optional(),
    identities,
    config: configValidation
});

module.exports.repositionServerValidation = Joi.object({
    targetId: Joi.number().allow(null).optional(),
    placement: Joi.string().valid('before', 'after').required(),
    folderId: Joi.number().allow(null).optional(),
    organizationId: Joi.number().allow(null).optional()
});

module.exports.configValidation = configValidation;

module.exports.importSSHConfigValidation = Joi.object({
    servers: Joi.array().items(Joi.object({
        name: Joi.string().required(),
        ip: Joi.string().allow("", null),
        port: Joi.number().allow(null),
        config: Joi.object().unknown(true).allow(null),
        identities: Joi.array().items(Joi.number().integer()).allow(null).description("Ids of existing identities"),
    }).unknown(true)).required(),
    folderId: Joi.number().integer().allow(null),
    organizationId: Joi.number().integer().allow(null),
});
