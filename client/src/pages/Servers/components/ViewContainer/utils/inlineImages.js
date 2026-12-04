const INLINE_IMAGE_MARKER = "\x1b]1337;File=";
const IMAGE_END_OSC = 7717;
const IMAGE_END_SEQUENCE = `\x1b]${IMAGE_END_OSC}\x07`;
const MAX_PENDING_LENGTH = 28_000_000;

const heldBackLength = (text) => {
    const longest = Math.min(text.length, INLINE_IMAGE_MARKER.length - 1);
    for (let length = longest; length > 0; length--) {
        if (INLINE_IMAGE_MARKER.startsWith(text.slice(-length))) return length;
    }
    return 0;
};

const findTerminator = (text, from) => {
    const bell = text.indexOf("\x07", from);
    const escape = text.indexOf("\x1b", from);
    if (bell === -1) return escape;
    if (escape === -1) return bell;
    return Math.min(bell, escape);
};

const withSize = (sequence) => {
    const separator = sequence.indexOf(":", INLINE_IMAGE_MARKER.length);
    if (separator === -1) return sequence;

    const header = sequence.slice(INLINE_IMAGE_MARKER.length, separator);
    if (/(^|;)size=/.test(header)) return sequence;

    const payload = sequence.slice(separator + 1);
    const size = Math.floor(payload.replace(/=+$/, "").length * 3 / 4);
    return `${INLINE_IMAGE_MARKER}${header};size=${size}:${payload}`;
};

const terminatorLength = (text, index) => {
    if (text[index] === "\x07") return 1;
    return text[index + 1] === "\\" ? 2 : 0;
};

export const createInlineImageNormalizer = () => {
    let pending = "";
    let scanned = 0;

    return (chunk) => {
        let input = pending + chunk;
        let output = "";
        pending = "";

        for (;;) {
            const start = scanned > 0 ? 0 : input.indexOf(INLINE_IMAGE_MARKER);
            if (start === -1) {
                const held = heldBackLength(input);
                pending = input.slice(input.length - held);
                return output + input.slice(0, input.length - held);
            }

            output += input.slice(0, start);
            input = input.slice(start);

            const end = findTerminator(input, Math.max(scanned, INLINE_IMAGE_MARKER.length));
            const awaitsTerminator = end === input.length - 1 && input[end] === "\x1b";
            if (end === -1 || awaitsTerminator) {
                if (input.length > MAX_PENDING_LENGTH) {
                    scanned = 0;
                    return output + input;
                }
                pending = input;
                scanned = awaitsTerminator ? end : input.length;
                return output;
            }

            const consumed = end + terminatorLength(input, end);
            output += withSize(input.slice(0, end)) + input.slice(end, consumed);
            if (consumed > end) output += IMAGE_END_SEQUENCE;
            input = input.slice(consumed);
            scanned = 0;
        }
    };
};

export const registerInlineImageCursor = (term, imageAddon) => term.parser.registerOscHandler(IMAGE_END_OSC, () => {
    const buffer = term.buffer.active;
    const row = buffer.baseY + buffer.cursorY;

    let column = buffer.cursorX;
    while (column < term.cols && imageAddon.getImageAtBufferCell(column, row)) column++;

    term._core.buffer.x = Math.min(column, term.cols - 1);
    return true;
});
