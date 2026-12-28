package protocol

import (
	"bytes"
	"encoding/binary"
	"unicode/utf8"
)

type (
	fieldRule   struct{ max, kind int }
	messageRule struct{ required, allowed uint32 }
)

func validRange(r Range) bool { return r.Min.Major == r.Max.Major && r.Min.Minor <= r.Max.Minor }
func validField(v []byte, r fieldRule) bool {
	if len(v) > r.max {
		return false
	}
	switch r.kind {
	case kindVersion, kindUint64:
		return len(v) == r.max
	case kindNonzero64:
		return len(v) == 8 && binary.BigEndian.Uint64(v) != 0
	case kindIdentifier:
		if len(v) == 0 {
			return false
		}
		for _, c := range v {
			if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || bytes.IndexByte([]byte("._:@+-"), c) >= 0) { //nolint:staticcheck // Positive allowed-character groups mirror the C validator.
				return false
			}
		}
		return true
	case kindText:
		return utf8.Valid(v) && bytes.IndexByte(v, 0) < 0
	case kindError:
		return len(v) == 2 && binary.BigEndian.Uint16(v) > uint16(ErrorOK) &&
			binary.BigEndian.Uint16(v) <= uint16(ErrorTemporaryError)
	case kindBytes:
		return true
	case kindOperation:
		if len(v) != 32 {
			return false
		}
		for _, c := range v {
			if (c < '0' || c > '9') && (c < 'a' || c > 'f') {
				return false
			}
		}
		return true
	case kindBoolean:
		return len(v) == 1 && v[0] <= 1
	}
	return false
}

// AuditFields decodes the bounded, single-valued attributes on a validated frame.
func AuditFields(b []byte) (map[string]string, error) {
	if len(b) > fieldRules[FieldAudit].max || !utf8.Valid(b) {
		return nil, ErrorInvalidRequest
	}
	attrs := make(map[string]string)
	for len(b) > 0 {
		line, rest, ok := bytes.Cut(b, []byte{'\n'})
		key, val, has := bytes.Cut(line, []byte{'='})
		if !ok || !has || len(val) == 0 || len(val) > 320 || attrs[string(key)] != "" {
			return nil, ErrorInvalidRequest
		}
		switch string(key) {
		case "kind",
			"sender",
			"recipient",
			"original_recipient",
			"original_id",
			"stage",
			"smtp",
			"enhanced",
			"reason",
			"host",
			"ip",
			"port",
			"router",
			"protocol",
			"queue_us",
			"index",
			"error",
			"incomplete":
		default:
			return nil, ErrorInvalidRequest
		}
		for _, c := range val {
			if c < 32 || c == 127 {
				return nil, ErrorInvalidRequest
			}
		}
		attrs[string(key)] = string(val)
		b = rest
	}
	if attrs["kind"] == "" {
		return nil, ErrorInvalidRequest
	}
	return attrs, nil
}

// Validate enforces framing bounds, canonical ordering and message schemas.
func Validate(f Frame) error {
	if f.Version.Major != Major || f.Version.Minor < Minor {
		return ErrorUnsupportedVersion
	}
	if f.Flags != 0 || len(f.Fields) > MaxFields {
		return ErrorInvalidFrame
	}
	rule, ok := messageRules[f.Type]
	if !ok {
		return ErrorUnsupportedMessage
	}
	if (f.Type == MsgMessageAccepted || f.Type == MsgNativeEvent) != (f.Sequence != 0) {
		return ErrorInvalidRequest
	}
	var seen uint32
	var previous uint16
	size := 0
	for _, v := range f.Fields {
		if v.ID == 0 || v.ID <= previous || len(v.Value) > 65535 {
			return ErrorInvalidFrame
		}
		previous = v.ID
		if len(v.Value)+4 > MaxPayload-size {
			return ErrorInvalidFrame
		}
		size += len(v.Value) + 4
		r, known := fieldRules[v.ID]
		if !known {
			if v.ID&0x8000 != 0 {
				return ErrorInvalidRequest
			}
			continue
		}
		bit := uint32(1) << v.ID
		if rule.allowed&bit == 0 || !validField(v.Value, r) {
			return ErrorInvalidRequest
		}
		if v.ID == FieldAudit {
			if _, err := AuditFields(v.Value); err != nil {
				return err
			}
		}
		seen |= bit
	}
	if f.Type == MsgLocalObservation && size+HeaderSize > 512 && (seen&(1<<FieldAudit) == 0 || size+HeaderSize > 5120) {
		return ErrorInvalidFrame
	}
	if seen&rule.required != rule.required {
		return ErrorInvalidRequest
	}
	if f.Type == MsgHello {
		a, b := f.Find(FieldMinVersion), f.Find(FieldMaxVersion)
		if len(a) != 2 || len(b) != 2 || !validRange(Range{Version{a[0], a[1]}, Version{b[0], b[1]}}) {
			return ErrorInvalidRequest
		}
	}
	return nil
}

// Negotiate chooses the highest common version and intersects capability bits.
// An error returns a zero version and zero capabilities.
func Negotiate(a, b Range, aCaps, bCaps uint64) (Version, uint64, error) {
	if !validRange(a) || !validRange(b) || a.Min.Major != b.Min.Major {
		return Version{}, 0, ErrorUnsupportedVersion
	}
	lo := max(a.Min.Minor, b.Min.Minor)
	hi := min(a.Max.Minor, b.Max.Minor)
	if lo > hi {
		return Version{}, 0, ErrorUnsupportedVersion
	}
	return Version{a.Min.Major, hi}, aCaps & bCaps, nil
}
