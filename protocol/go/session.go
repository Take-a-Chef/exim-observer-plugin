package protocol

import (
	"bytes"
	"encoding/binary"
)

// Control limits are measured in identifiers and bytes respectively.
const (
	MaxQueuePage       = 128
	MaxInspectionBytes = 32768
)

// RequiredCapabilities returns the complete gate for a validated event or
// command request. Local submissions have no place on a negotiated link.
func RequiredCapabilities(f Frame) (uint64, error) {
	caps, err := baseCapabilities(f)
	if err != nil {
		return 0, err
	}
	// An empty details field may have a nil value before encoding.
	for _, field := range f.Fields {
		switch field.ID {
		case FieldQueueName:
			caps |= CapNamedQueue
		case FieldDetails:
			caps |= CapEventDetails
		case FieldAudit:
			caps |= CapAuditEvents | CapDurableEvents
		}
	}
	return caps, nil
}

func baseCapabilities(f Frame) (uint64, error) {
	switch f.Type {
	case MsgQueuePending:
		return CapControlV1 | CapQueuePending, nil
	case MsgQueueStats:
		return CapControlV1 | CapQueueStats, nil
	case MsgMessageEnvelope:
		return CapControlV1 | CapEnvelope, nil
	case MsgDiagnostics:
		return CapControlV1 | CapDiagnostics, nil
	case MsgMessageMove:
		return CapControlV1 | CapQueueControl | CapMove, nil
	case MsgMessageEditSender:
		return CapControlV1 | CapQueueControl | CapEditSender, nil
	case MsgMessageAddRecipient:
		return CapControlV1 | CapQueueControl | CapAddRecipient, nil
	case MsgMessageBounce:
		return CapControlV1 | CapQueueControl | CapBounce, nil
	case MsgMessageAccepted, MsgNativeEvent:
		caps := CapEvents
		if f.Type == MsgNativeEvent {
			caps |= CapNativeEvents
			switch string(f.Find(FieldNativeName)) {
			case "report:dsn", "report:arf":
				if f.Find(FieldEximID) == nil || f.Find(FieldAudit) == nil {
					return 0, ErrorInvalidRequest
				}
				caps |= CapAuditReports
			}
		}
		if f.Find(FieldTrackingID) != nil {
			caps |= CapTracking
		}
		return caps, nil
	case MsgQueueCount:
		return CapQueueCount, nil
	case MsgQueueList, MsgQueueGet:
		return CapControlV1 | CapQueueList, nil
	case MsgMessageGetHeaders:
		return CapControlV1 | CapMessageHeaders, nil
	case MsgMessageGetBody:
		return CapControlV1 | CapMessageBody, nil
	case MsgMessageGetLog:
		return CapControlV1 | CapMessageLog, nil
	case MsgMessageFreeze:
		return CapControlV1 | CapQueueControl | CapFreeze, nil
	case MsgMessageThaw:
		return CapControlV1 | CapQueueControl | CapThaw, nil
	case MsgMessageRetry:
		return CapControlV1 | CapQueueControl | CapRetry, nil
	case MsgMessageForceDelivery:
		return CapControlV1 | CapQueueControl | CapForceDelivery, nil
	case MsgMessageRemove:
		return CapControlV1 | CapQueueControl | CapRemove, nil
	default:
		return 0, ErrorUnsupportedMessage
	}
}

// CheckResponse checks both schemas and correlates a terminal response with
// one command. A correlated ERROR returns its wire code as an error.
func CheckResponse(request, response Frame) error {
	if err := Validate(request); err != nil {
		return err
	}
	if err := Validate(response); err != nil {
		return err
	}
	if request.Version != response.Version {
		return ErrorUnsupportedVersion
	}
	if _, err := RequiredCapabilities(request); err != nil || request.Find(FieldRequestID) == nil {
		return ErrorInvalidRequest
	}
	if !bytes.Equal(request.Find(FieldRequestID), response.Find(FieldRequestID)) {
		return ErrorInvalidRequest
	}
	if response.Type == MsgError {
		return Code(binary.BigEndian.Uint16(response.Find(FieldErrorCode)))
	}
	// Both request namespaces share the command ID in the low byte.
	if response.Type != MsgQueueCountResponse-CommandQueueCount+(request.Type&0xff) ||
		!bytes.Equal(request.Find(FieldOperationID), response.Find(FieldOperationID)) {
		return ErrorInvalidRequest
	}
	if request.Type == MsgQueueList {
		return checkPage(request, response)
	}
	if field := request.Find(FieldLimit); field != nil {
		limit := binary.BigEndian.Uint64(field)
		if limit > MaxInspectionBytes || uint64(len(response.Find(FieldData))) > limit {
			return ErrorInvalidRequest
		}
	}
	return nil
}

func checkPage(request, response Frame) error {
	limit := binary.BigEndian.Uint64(request.Find(FieldLimit))
	if limit > MaxQueuePage {
		return ErrorInvalidRequest
	}
	data := response.Find(FieldData)
	prev := request.Find(FieldCursor)
	for len(data) > 0 {
		item, rest, found := bytes.Cut(data, []byte{'\n'})
		if !found || limit == 0 || bytes.Compare(item, prev) <= 0 || !validField(item, fieldRules[FieldCursor]) {
			return ErrorInvalidRequest
		}
		prev, data = item, rest
		limit--
	}
	if cursor := response.Find(
		FieldCursor,
	); cursor != nil &&
		(len(response.Find(FieldData)) == 0 || !bytes.Equal(cursor, prev)) {
		return ErrorInvalidRequest
	}
	return nil
}
