import assert from 'node:assert/strict';
import test from 'node:test';
import {gobbleBridge, gobblePointerRecord} from './gobble-bridge.mjs';

test('guest bridge preserves packet order and waits for receipt', () => {
    const mailbox = [], sent = [];
    const events = new Map();
    const socket = {
        readyState: 1,
        addEventListener: (name, listener) => events.set(name, listener),
        send: packet => sent.push([...packet]),
        close: () => events.get('close')(),
    };
    const bridge = gobbleBridge(bytes => mailbox.push(new TextDecoder().decode(bytes)), () => socket);
    const command = (op, body = '') => bridge.command(`777;gobble;${op};17;${body}`);
    command('open');
    events.get('open')();
    command('send', 'CAI=');
    assert.deepEqual(sent, [[8, 2]]);
    for (const byte of [4, 9]) events.get('message')({data: Uint8Array.of(byte).buffer});
    assert.deepEqual(mailbox, [
        '\x1b[200~SILKIE-GOBBLE;17;0;1;\x1b[201~',
        '\x1b[200~SILKIE-GOBBLE;17;1;3;BA==\x1b[201~',
    ]);
    command('ack', '1');
    assert.equal(mailbox[2], '\x1b[200~SILKIE-GOBBLE;17;2;3;CQ==\x1b[201~');
    command('close');
});

test('game pointer records preserve independent contacts, outside coordinates and cancellation', () => {
    const frame = {selector:'tablet-pointer', fields: {
        op:'event', v:'1', kind:'2', device:'0', contact:'17', phase:'1', x:'2048', y:'4096',
    }};
    assert.equal(gobblePointerRecord(frame, 400, 230),
        'SILKIE-GOBBLE-POINTER;2;0;17;1;2048;4096;400;230');
    Object.assign(frame.fields, {contact:'19', phase:'4', x:'-41'});
    assert.equal(gobblePointerRecord(frame, 400, 230),
        'SILKIE-GOBBLE-POINTER;2;0;19;4;-41;4096;400;230');
    frame.fields.phase = '6';
    assert.equal(gobblePointerRecord(frame, 400, 230), null);
});
