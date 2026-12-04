const ST = "(?:\\x07|\\x1b\\\\)";

const QUERIES = [
    "\\x1b\\[\\??\\d*n",
    "\\x1b\\[[>=]?\\d*c",
    "\\x1b\\[>\\d*q",
    "\\x1b\\[\\??\\d+\\$p",
    "\\x1b\\[(?:1[3-9]|2[01])(?:;\\d+)?t",
    "\\x1b\\[\\?\\d+(?:;\\d+)+S",
    "\\x1b\\[\\?u",
    `\\x1b\\](?:4;\\d+|1\\d|52;[^;\\x07\\x1b]*);\\?${ST}`,
    "\\x1bP[$+]q[^\\x1b]*\\x1b\\\\",
];

const REPLIES = [
    "\\x1b\\[\\??\\d+;\\d+(?:;\\d+)?R",
    "\\x1b\\[\\??\\d+n",
    "\\x1b\\[[?>=][\\d;]*c",
    "\\x1b\\[\\??\\d+;\\d+\\$y",
    "\\x1b\\[[4689];\\d+;\\d+t",
    "\\x1b\\[\\?\\d+(?:;\\d+)+S",
    "\\x1b\\[\\?\\d+u",
    `\\x1b\\](?:4;\\d+|1\\d|52;[^;\\x07\\x1b]*);[^\\x07\\x1b]*${ST}`,
    "\\x1bP[01]?[$+>!][^\\x1b]*\\x1b\\\\",
];

const QUERY_PATTERN = new RegExp(QUERIES.join("|"), "g");
const REPLY_PATTERN = new RegExp(`^(?:${REPLIES.join("|")})+$`);

const stripTerminalQueries = (output) => output.replace(QUERY_PATTERN, "");

const isTerminalReply = (input) => REPLY_PATTERN.test(input);

module.exports = { stripTerminalQueries, isTerminalReply };
