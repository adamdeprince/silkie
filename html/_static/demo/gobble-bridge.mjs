const endpoint = 'wss://gobble.goblinreactor.com/api/ws';
const prefix = '777;gobble;';
const inputLimit = 512; // Gobble Protocol's maximum client WebSocket message.
const stallTimeout = 3000; // Same stall deadline as the farm's WebSocket writer.

export function gobbleBridge(deliver, openSocket = () => new WebSocket(endpoint)) {
    const encoder = new TextEncoder();
    let session;

    function record(owner, kind, bytes = new Uint8Array()) {
        if (session !== owner) return;
        const body = bytes.toBase64?.() ?? btoa(Array.from(bytes, byte => String.fromCharCode(byte)).join(''));
        // Bracketed paste preserves the record as a single app input event.
        // The body is Base64, with no terminal controls or literal newlines.
        deliver(encoder.encode(`\x1b[200~SILKIE-GOBBLE;${owner.id};${owner.sequence};${kind};${body}\x1b[201~`));
    }

    function close() {
        if (!session) return;
        const old = session;
        session = null;
        clearTimeout(old.deadline);
        old.socket?.close();
    }

    function drain(owner) {
        if (owner.deadline || !owner.queue.length) return;
        owner.sequence = (owner.sequence + 1) >>> 0;
        record(owner, 3, owner.queue.shift());
        // On a stall, reconnect to obtain a complete snapshot rather than
        // dropping a delta that a later server frame might depend on.
        owner.deadline = setTimeout(() => owner.socket.close(), stallTimeout);
    }

    function start(id) {
        close();
        const owner = {id, socket: null, sequence: 0, queue: [], deadline: null};
        session = owner;
        let socket;
        try { socket = openSocket(); }
        catch { record(owner, 2); return; }
        owner.socket = socket;
        socket.binaryType = 'arraybuffer';
        socket.addEventListener('open', () => record(owner, 1));
        socket.addEventListener('message', ({data: packet}) => {
            if (session !== owner) return;
            if (!(packet instanceof ArrayBuffer)) { socket.close(); return; }
            owner.queue.push(new Uint8Array(packet));
            drain(owner);
        });
        socket.addEventListener('close', () => {
            clearTimeout(owner.deadline);
            owner.queue.length = 0;
            record(owner, 2);
        });
    }

    return {
        close,
        command(payload) {
            if (!payload.startsWith(prefix)) return;
            const [command, id, body, extra] = payload.slice(prefix.length).split(';');
            if (extra !== undefined || !/^[0-9]{1,20}$/.test(id) || BigInt(id) >= 2n ** 64n) return;
            if (command === 'open' && !body) {
                start(id);
            } else if (session?.id === id) {
                const owner = session;
                if (command === 'close' && !body) close();
                else if (command === 'send' && owner.socket?.readyState === 1
                        && body && body.length <= Math.ceil(inputLimit / 3) * 4) {
                    let packet;
                    try { packet = Uint8Array.from(atob(body), c => c.charCodeAt(0)); }
                    catch { return; }
                    if (packet.length <= inputLimit) owner.socket.send(packet);
                } else if (command === 'ack' && body === String(owner.sequence) && owner.deadline) {
                    clearTimeout(owner.deadline);
                    owner.deadline = null;
                    drain(owner);
                }
            }
        },
    };
}

// The Linux game reads these contacts as single terminal input records, just
// like its socket packets. No raw OSC is delivered to its keyboard decoder.
export function gobblePointerRecord(frame, width, height) {
    if (frame?.selector !== 'tablet-pointer') return null;
    const {op, v, kind, device, contact, phase, x, y} = frame.fields;
    if (op !== 'event' || v !== '1' || !['1', '2'].includes(kind)
        || !['1', '2', '3', '4', '5'].includes(phase)
        || ![device, contact].every(value => /^\d+$/.test(value ?? ''))
        || ![x, y].every(value => /^-?\d+$/.test(value ?? ''))
        || ![width, height].every(value => Number.isFinite(value) && value > 0)) return null;
    return `SILKIE-GOBBLE-POINTER;${kind};${device};${contact};${phase};${x};${y};${width};${height}`;
}
