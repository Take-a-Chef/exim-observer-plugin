package protocol

import (
	"encoding/binary"
	"errors"
	"os"
	"testing"
)

func controlFixture(t *testing.T, name string) Frame {
	t.Helper()
	//nolint:gosec // Names come from the fixed fixture table below.
	b, err := os.ReadFile("../testdata/valid/draft01-" + name + ".bin")
	if err != nil {
		t.Fatal(err)
	}
	f, err := Decode(b)
	if err != nil {
		t.Fatal(err)
	}
	return f
}

func TestCommandContracts(t *testing.T) {
	for name, gate := range map[string]uint64{
		"queue-count": CapQueueCount, "control-list": CapControlV1 | CapQueueList, "control-get": CapControlV1 | CapQueueList,
		"control-headers": CapControlV1 | CapMessageHeaders, "control-body": CapControlV1 | CapMessageBody,
		"control-log": CapControlV1 | CapMessageLog, "control-freeze": CapControlV1 | CapQueueControl | CapFreeze,
		"control-thaw": CapControlV1 | CapQueueControl | CapThaw, "control-remove": CapControlV1 | CapQueueControl | CapRemove,
		"control-retry": CapControlV1 | CapQueueControl | CapRetry, "control-force": CapControlV1 | CapQueueControl | CapForceDelivery,
	} {
		t.Run(name, func(t *testing.T) {
			req := controlFixture(t, name)
			resp := controlFixture(t, name+"-response")
			if got, err := RequiredCapabilities(req); err != nil || got != gate {
				t.Fatal(got, err)
			}
			if err := CheckResponse(req, resp); err != nil {
				t.Fatal(err)
			}
			resp.Fields[0].Value[0]++
			if !errors.Is(CheckResponse(req, resp), ErrorInvalidRequest) {
				t.Fatal("accepted wrong request ID")
			}
		})
	}
}

func TestResponseConflicts(t *testing.T) {
	for _, name := range []string{"control-remove", "control-list", "control-log"} {
		req := controlFixture(t, name)
		resp := controlFixture(t, name+"-response")
		switch name {
		case "control-remove":
			resp.Fields[1].Value[0] = 'a'
		case "control-list":
			resp.Fields[2].Value[0] = 'Z'
		case "control-log":
			req.Fields[3].Value[7] = 1
		}
		if !errors.Is(CheckResponse(req, resp), ErrorInvalidRequest) {
			t.Fatal(name)
		}
	}
	if !errors.Is(
		CheckResponse(controlFixture(t, "queue-count"), controlFixture(t, "error")),
		ErrorUnsupportedVersion,
	) {
		t.Fatal("wrong code")
	}
	if !errors.Is(
		CheckResponse(controlFixture(t, "control-body"), controlFixture(t, "control-log-response")),
		ErrorInvalidRequest,
	) {
		t.Fatal("wrong type")
	}
}

func TestEventGates(t *testing.T) {
	f := controlFixture(t, "message-accepted")
	if got, err := RequiredCapabilities(f); err != nil || got != CapEvents|CapTracking {
		t.Fatal(got, err)
	}
	if got, err := RequiredCapabilities(
		controlFixture(t, "native-event"),
	); err != nil ||
		got != CapEvents|CapNativeEvents {
		t.Fatal(got, err)
	}
	if _, err := RequiredCapabilities(
		controlFixture(t, "local-observation"),
	); !errors.Is(
		err,
		ErrorUnsupportedMessage,
	) {
		t.Fatal(err)
	}
}

func TestOperationGates(t *testing.T) {
	for name, caps := range map[string]uint64{
		"pending": CapQueuePending,
		"stats":   CapQueueStats, "diagnostics": CapDiagnostics, "envelope": CapEnvelope,
		"edit-sender": CapQueueControl | CapEditSender, "add-recipient": CapQueueControl | CapAddRecipient,
		"move": CapQueueControl | CapMove, "bounce": CapQueueControl | CapBounce,
	} {
		req := controlFixture(t, "control-"+name)
		if gate, err := RequiredCapabilities(req); err != nil || gate != CapControlV1|caps {
			t.Fatal(name, gate, err)
		}
		if err := CheckResponse(req, controlFixture(t, "control-"+name+"-response")); err != nil {
			t.Fatal(name, err)
		}
	}
	for name, caps := range map[string]uint64{"native-details": CapEvents | CapNativeEvents | CapEventDetails, "named-count": CapQueueCount | CapNamedQueue} {
		if gate, err := RequiredCapabilities(controlFixture(t, name)); err != nil || gate != caps {
			t.Fatal(name, gate, err)
		}
	}
}

func TestInspectionResponseLimit(t *testing.T) {
	for _, name := range []string{"control-headers", "control-body", "control-log"} {
		t.Run(name, func(t *testing.T) {
			req := controlFixture(t, name)
			resp := controlFixture(t, name+"-response")
			binary.BigEndian.PutUint64(req.Find(FieldLimit), MaxInspectionBytes)
			if err := CheckResponse(req, resp); err != nil {
				t.Fatal(err)
			}
			binary.BigEndian.PutUint64(req.Find(FieldLimit), MaxInspectionBytes+1)
			if err := CheckResponse(req, resp); !errors.Is(err, ErrorInvalidRequest) {
				t.Fatalf("accepted oversized inspection limit with short response: %v", err)
			}
		})
	}
}

func TestReportCapabilities(t *testing.T) {
	for _, name := range []string{"report-dsn", "report-arf"} {
		f := controlFixture(t, name)
		want := CapEvents | CapNativeEvents | CapDurableEvents | CapAuditEvents | CapAuditReports
		if got, err := RequiredCapabilities(f); err != nil || got != want {
			t.Fatalf("%s: %x %v", name, got, err)
		}
		f.Fields = f.Fields[:len(f.Fields)-1]
		if _, err := RequiredCapabilities(f); !errors.Is(err, ErrorInvalidRequest) {
			t.Fatal("missing audit", err)
		}
	}
}

func TestEmptyEventDetailsCapability(t *testing.T) {
	f := controlFixture(t, "native-event")
	f.Fields = append(f.Fields, Field{ID: FieldDetails})
	wire, err := Encode(f)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := Decode(wire)
	if err != nil {
		t.Fatal(err)
	}
	want := CapEvents | CapNativeEvents | CapEventDetails
	for _, frame := range []Frame{f, decoded} {
		if got, err := RequiredCapabilities(frame); err != nil || got != want {
			t.Fatalf("empty details: got %x, want %x, err %v", got, want, err)
		}
	}
}
