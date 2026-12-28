#!/usr/bin/env python3
"""Explicit golden update only: independently serialize fixed semantic objects."""
import json
import pathlib
import struct

ROOT = pathlib.Path(__file__).resolve().parent.parent


def u64(n): return struct.pack('!Q', n).hex()
def txt(s): return s.encode().hex()
def frame(kind, fields, sequence=0, minor=1):
    return {'major': 0, 'minor': minor, 'type': kind, 'flags': 0, 'sequence': sequence,
            'fields': [{'id': i, 'hex': h} for i, h in fields]}

def encode(f):
    payload = b''.join(struct.pack('!HH', x['id'], len(bytes.fromhex(x['hex']))) + bytes.fromhex(x['hex']) for x in f['fields'])
    return struct.pack('!4sBBHIIQ', b'EXOB', f['major'], f['minor'], f['type'], f['flags'], len(payload), f['sequence']) + payload


def save(name, f, code=0, wire=None):
    kind = 'invalid' if code else 'valid'
    wire = encode(f) if wire is None else wire
    path = ROOT / 'testdata' / kind / ('draft01-' + name)
    data = {'name': name, 'protocol_version': '0.1', 'semantic': f, 'expected_decoded': f if not code else None,
            'expected_error': code, 'binary_hex': wire.hex()}
    path.with_suffix('.json').write_text(json.dumps(data, indent=2)+'\n')
    path.with_suffix('.bin').write_bytes(wire)


hello = frame(1, [(1,'0001'), (2,'0001'), (4,u64(16387))])
accepted = frame(0x102, [(6,txt('mx-1')), (7,txt('track-1')), (8,txt('1abc-000001-XY')), (10,txt('event-42')), (11,u64(1700000000000000)), (15,txt('sender@example.org'))], 42)
error = frame(3,[(5,u64(7)),(13,'0002'),(14,txt('No overlap: café'))])
for n,f in [('hello',hello),('hello-ack',frame(2,[(3,'0001'),(4,u64(1))])),('hello-incompatible-range',frame(1,[(1,'0100'),(2,'0102'),(4,u64(1))])),('message-accepted',accepted),('queue-count',frame(0x202,[(5,u64(7))])),('queue-count-response',frame(0x402,[(5,u64(7)),(12,u64(19))])),('error',error),('optional-extension',frame(1,[(1,'0001'),(2,'0001'),(4,u64(1)),(100,'abcd')],minor=2)),('empty-optional-text',frame(3,[(13,'0001'),(14,'')]))]: save(n,f)
raw=encode(hello)
for n,b in [('empty',b''),('wrong-magic',b'NOPE'+raw[4:]),('truncated-header',raw[:23]),('truncated-payload',raw[:-1]),('trailing-byte',raw+b'\x00'),('oversized-payload',raw[:12]+struct.pack('!I',65537)+raw[16:]),('integer-overflow',raw[:12]+b'\xff'*4+raw[16:]),('truncated-tlv',raw[:12]+struct.pack('!I',1)+raw[16:24]+b'\x00'),('tlv-overrun',raw[:26]+b'\xff\xff'+raw[28:])]: save(n,hello,1,b)
for n,f,code in [
 ('unknown-message',frame(0x999,[]),3),('reserved-event',frame(0x101,[]),3),
 ('unknown-required',frame(1,[(1,'0001'),(2,'0001'),(4,u64(1)),(0x8001,'')]),5),
 ('duplicate-fields',frame(1,[(1,'0001'),(1,'0001'),(2,'0001'),(4,u64(1))]),1),
 ('unordered-fields',frame(1,[(2,'0001'),(1,'0001'),(4,u64(1))]),1),
 ('missing-field',frame(1,[(1,'0001'),(2,'0001')]),5),
 ('invalid-range',frame(1,[(1,'0002'),(2,'0001'),(4,u64(1))]),5),
 ('zero-request-id',frame(0x202,[(5,u64(0))]),5),
 ('wrong-integer-width',frame(0x202,[(5,'01')]),5),
 ('invalid-enum',frame(3,[(13,'ffff')]),5),
 ('ok-in-error',frame(3,[(13,'0000')]),5),
 ('invalid-utf8',frame(3,[(13,'0001'),(14,'c080')]),5),
 ('surrogate-utf8',frame(3,[(13,'0001'),(14,'eda080')]),5),
 ('unicode-overflow',frame(3,[(13,'0001'),(14,'f4908080')]),5),
 ('nul-text',frame(3,[(13,'0001'),(14,'610062')]),5),
 ('oversized-error-text',frame(3,[(13,'0001'),(14,'61'*1025)]),5),
 ('too-many-fields',frame(1,[(1,'0001'),(2,'0001'),(4,u64(1))]+[(i,'') for i in range(100,130)]),1),
 ('forbidden-known-field',frame(0x202,[(5,u64(1)),(6,txt('mx'))]),5),
 ('event-zero-sequence',frame(0x102,[(6,'61'),(8,'62'),(10,'63'),(11,u64(0))]),5),
 ('empty-identifier',frame(0x102,[(6,''),(8,'62'),(10,'63'),(11,u64(0))],1),5),
 ('oversized-tracking-id',frame(0x102,[(6,'61'),(7,'61'*129),(8,'62'),(10,'63'),(11,u64(0))],1),5),
 ('invalid-identifier',frame(0x102,[(6,'612062'),(8,'62'),(10,'63'),(11,u64(0))],1),5)]: save(n,f,code)
save('maximum-fields',frame(1,[(1,'0001'),(2,'0001'),(4,u64(1))]+[(i,'') for i in range(100,129)]))
save('zero-tag',frame(1,[(0,''),(1,'0001'),(2,'0001'),(4,u64(1))]),1)
save('uint64-maximum',frame(0x402,[(5,u64(2**64-1)),(12,u64(2**64-1))]))
save('unicode-boundaries',frame(3,[(13,'0001'),(14,txt('\u0080\u07ff\u0800\ud7ff\ue000\U00010000\U0010ffff'))]))
f=dict(hello); f['major']=1; save('unsupported-major',f,2)
f=dict(hello); f['minor']=0; save('unsupported-minor',f,2)
f=dict(hello); f['flags']=1; save('reserved-flags',f,1)
f=dict(hello); f['sequence']=1; save('control-sequence',f,5)
# Maximum payload exactly, using unknown optional values (no application semantics).
f=frame(1,[(1,'0001'),(2,'0001'),(4,u64(1)),(100,'61'*(65536-28))]); save('maximum-payload',f)
f=frame(1,[(1,'0001'),(2,'0001'),(4,u64(1)),(100,'61'*(65537-28))]); save('one-over-maximum',f,1)
cases=[{'name':'overlap','a':[1,0,1,2],'b':[1,1,1,4],'a_caps':9,'b_caps':3,'selected':[1,2],'caps':1,'error':0}, {'name':'no-major-overlap','a':[1,0,1,1],'b':[2,0,2,1],'a_caps':1,'b_caps':1,'selected':[0,0],'caps':0,'error':2}, {'name':'no-minor-overlap','a':[1,0,1,1],'b':[1,2,1,4],'a_caps':1,'b_caps':1,'selected':[0,0],'caps':0,'error':2}, {'name':'reversed','a':[1,2,1,0],'b':[1,0,1,4],'a_caps':0,'b_caps':0,'selected':[0,0],'caps':0,'error':2}, {'name':'mixed-major-range','a':[0,1,1,0],'b':[1,0,1,4],'a_caps':0,'b_caps':0,'selected':[0,0],'caps':0,'error':2}, {'name':'no-capabilities','a':[0,1,0,1],'b':[0,1,0,1],'a_caps':1,'b_caps':2,'selected':[0,1],'caps':0,'error':0}]
(ROOT/'testdata/compatibility/negotiation.json').write_text(json.dumps(cases,indent=2)+'\n')

observation = [(8, txt('1abc-000001-XY')), (11, u64(42)), (16, txt('msg:delivery'))]
native = [(6, txt('mx-1')), (10, txt('event-7')), *observation[1:]]
save('local-observation', frame(0x601, observation))
save('oversize-observation', frame(0x601, observation + [(100, '61'*500)]), 1)
save('sequenced-observation', frame(0x601, observation, 7), 5)
save('native-event', frame(0x111, native, 7))
save('native-no-sequence', frame(0x111, native), 5)
save('native-no-name', frame(0x111, native[:-1], 7), 5)

request = [(5, u64(1))]
target = [(8, txt('1abcDE-00000000001-aB02'))]
operation = [(20, txt('01ab' * 8))]
for i, command in enumerate(['list', 'count', 'get', 'freeze', 'thaw', 'remove', 'retry',
                             'force', 'headers', 'body', 'log'], 1):
    if i == 2:
        continue
    if i == 1:
        args = [(18, u64(3)), (21, txt('1abcDD-000001-XY'))]
        result = [(19, target[0][1] + '0a'), (21, target[0][1])]
    elif i == 3:
        args, result = target, [(22, '01'), (23, u64(5))]
    elif i <= 8:
        args, result = target + operation, operation
    else:
        args, result = target + [(17, u64(0)), (18, u64(3))], [(19, 'ff000a')]
    kind = (0x200 if i <= 8 else 0x300) + i
    save('control-' + command, frame(kind, request + args))
    save('control-' + command + '-response', frame(0x400 + i, request + result))
    save('control-' + command + '-incomplete', frame(kind, request), 5)
save('control-eof', frame(0x40a, request + [(19, '')]))
save('control-invalid-token', frame(0x206, request + target + [(20, txt('F'*32))]), 5)
save('control-invalid-flag', frame(0x403, request + [(22, '02'), (23, u64(0))]), 5)
save('control-zero-limit', frame(0x201, request + [(18, u64(0))]), 5)

save('event-ack',frame(4,[(6,txt('mx-1')),(27,u64(7))]))
save('event-ack-zero',frame(4,[(6,txt('mx-1')),(27,u64(0))]),5)
save('native-details',frame(273,native+[(25,txt('recipient=1 bytes=180'))],7))
save('oversize-details',frame(273,native+[(25,txt('x'*321))],7),5)
save('named-count',frame(514,request+[(24,txt('slow'))]))
save('bad-queue',frame(514,request+[(24,txt('a/b'))]),5)
for i, command in enumerate(['stats','envelope','diagnostics','move','add-recipient','edit-sender','bounce'],12):
    args = [] if i in (12,14) else target if i==13 else target+operation
    if 15<=i<=17:
        args += [(26,txt('slow' if i==15 else 'a@example.test'))]
    payload = '123\ns@example.test\n0a@example.test\n' if i==13 else '{}'
    save('control-'+command,frame(768+i,request+args))
    save('control-'+command+'-response',frame(1024+i,request+([(19,txt(payload))] if i<15 else operation)))
    save('control-'+command+'-missing',frame(768+i,args),5)

audit = 'kind=delivered\nsender=ana@example.org\nrecipient="Dos Nombres"@example.org\nsmtp=250\n'
save('audit-delivery', frame(273, native+[(28,txt(audit))],7))
for case,value in [('duplicate','kind=failed\n'),('unknown','body=test\n'),('missing-lf','host=mx'),('cr','host=mx\r\n'),('overlong','recipient='+'a'*321+'\n')]:
    save('audit-'+case,frame(273,native+[(28,txt(audit+value))],7),5)
save('audit-no-kind',frame(273,native+[(28,txt('sender=<>\n'))],7),5)
save('audit-local-long',frame(1537,[(11,u64(1)),(16,txt('msg:delivery')),(28,txt('kind=delivered\nsender='+'a'*300+'\nrecipient='+'b'*300+'\n'))]))

pending = [(19, txt('123\ns@example.test\n0a@example.test\n')), (22, '00'), (23, u64(6))]
save('control-pending', frame(787, request + target))
save('control-pending-response', frame(1043, request + pending))
save('control-pending-missing', frame(787, request), 5)
save('control-pending-incomplete', frame(1043, request + pending[:-1]), 5)
save('audit-hint', frame(273, native+[(28,txt('kind=deferred\nreason=hint_greylisting\nsmtp=451\n'))],7))
for kind, attrs in [('dsn', 'stage=failed\nenhanced=5.1.1\nrecipient=a@example.org\n'), ('arf', 'stage=abuse\n')]:
    fields = [(6, txt('mx-1')), (8, txt('1abcde-012345-AB')), (10, txt('event-7')), observation[1],
              (16, txt('report:'+kind)), (28, txt('kind='+kind+'\nindex=1\n'+attrs))]
    save('report-'+kind, frame(273, fields, 7))
