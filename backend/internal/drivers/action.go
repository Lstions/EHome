package drivers

import "encoding/json"

// ControlAction is a declarative, driver-owned description of one bounded
// physical read. It contains no database, transport, authorization, or user
// supplied command bytes. deviceaction validates and compiles this narrow
// contract into the shared ChannelCmdV2 envelope.
type ControlAction struct {
	ID          string
	Version     int
	Name        string
	Description string
	Semantics   string
	Risk        string
	// RiskReason is the user-facing reason shown next to the risk badge.
	// High/critical actions should always provide it.
	RiskReason string
	// Exposure scopes the action to a UI surface: automation (rule builder),
	// diagnostic (device detail reads), configuration (raw parameter writes).
	// Empty means derive from semantics/ID prefix in deviceaction.Register.
	Exposure string
	// ExecutionShape describes the physical workflow required by the action.
	// single is the currently deployed one-request envelope; bounded_sequence
	// is reserved for a fixed, server-compiled sequence (readback/finally),
	// never for a browser supplied script.
	ExecutionShape string
	// Internal marks a hidden action that only the backend orchestrator may
	// enqueue as an internal child command. It must never be exposed as a
	// user-callable catalog action and external Create/HTTP paths reject it.
	Internal bool
	// Verification is the evidence required before the action may become
	// SUCCEEDED.  It is metadata as well as a review gate: an ACK alone is not
	// a readback or reboot observation.
	Verification string
	// AtMostOnce means that after a physical dispatch has been accepted, a
	// transport retry is forbidden and an ambiguous result must become UNKNOWN.
	AtMostOnce bool
	MaxSteps   uint8
	// Enabled is an explicit per-action rollout gate. It must remain false
	// until the action has passed its own protocol and hardware evidence gate.
	Enabled       bool
	TXData        []byte
	ReadSize      uint32
	RXTimeoutMS   uint32
	PostTXDelayMS uint32
	// Parameters stays declarative and scalar-only. Driver code cannot attach
	// executable validation or a template; deviceaction turns it into the
	// server-side restricted schema before any request is accepted.
	Parameters []ControlParameter
	// Setting describes how this action is presented in a device parameter
	// settings page. It is presentation metadata only; validation still comes
	// from Parameters/InputSchema and the driver decides the physical workflow.
	Setting *SettingSpec `json:"setting,omitempty"`
	// AvailabilityCode/Reason make a known-but-not-yet-safe capability visible
	// in the catalog without manufacturing a command frame.  Examples include
	// protocol_unverified and hardware_evidence_required.
	AvailabilityCode   string
	AvailabilityReason string
	// Presets are one-click parameter bundles for semantically simple actions
	// (for example BMS charge/discharge MOS). Declarative data only; the driver
	// still owns the physical plan.
	Presets []map[string]any
}

type ControlParameter struct {
	Name      string
	Type      string
	Required  bool
	Minimum   *float64
	Maximum   *float64
	MinLength *uint32
	MaxLength *uint32
	Enum      []string
}

// ControlActionProvider is deliberately optional so existing parsing-only
// drivers remain source compatible and cannot accidentally expose controls.
type ControlActionProvider interface {
	ControlActions() []ControlAction
}

// CompiledControlStep is returned by trusted in-process Driver code only. It
// is never decoded from a browser request or DeviceConfig JSON.
type CompiledControlStep struct {
	TXData        []byte
	ReadSize      uint32
	RXTimeoutMS   uint32
	PostTXDelayMS uint32
}

// CompiledControlPlan is the driver-owned representation of a bounded
// physical workflow. It is intentionally made of the same bounded steps as
// ChannelCmdV2; no arbitrary script or branching data can enter the plan.
type CompiledControlPlan struct {
	Steps           []CompiledControlPlanStep
	AtMostOnce      bool
	RequiresFinally bool
}

type CompiledControlPlanStep struct {
	ID            string
	Kind          string
	TXData        []byte
	ReadSize      uint32
	RXTimeoutMS   uint32
	PostTXDelayMS uint32
}

// ControlActionCompiler is intentionally separate from ControlActionProvider:
// parsing-only drivers cannot accidentally make a parameterized action
// executable. The server persists canonical params and invokes this compiler
// again for a retry, so implementations must be deterministic.
type ControlActionCompiler interface {
	CompileControlAction(actionID string, params json.RawMessage) (CompiledControlStep, error)
}

// ControlActionAddressCompiler is an optional target-aware compiler for
// addressed protocols.  The EdgeDevice owns the physical address; drivers
// that put that address into their wire frame implement this interface so a
// shared action definition cannot accidentally broadcast to/falsely target
// address 1 on a multi-device bus.
type ControlActionAddressCompiler interface {
	CompileControlActionForAddress(actionID string, params json.RawMessage, address uint8) (CompiledControlStep, error)
}

// ControlActionPlanCompiler is optional. It is required only by actions whose
// execution_shape is bounded_sequence, such as rain clear (read → write →
// readback). The node must advertise a matching batch/NVS capability before
// the plan can be dispatched.
type ControlActionPlanCompiler interface {
	CompileControlActionPlan(actionID string, params json.RawMessage) (CompiledControlPlan, error)
}

// ControlActionPlanCompilerForAddress is the plan-level counterpart of
// ControlActionAddressCompiler.  Drivers whose bounded plans embed a Modbus
// unit address implement this interface so a shared multi-device bus never
// executes a plan against the hard-coded address 1.  When implemented, the
// dispatcher binds every plan step to the EdgeDevice-owned physical address.
type ControlActionPlanCompilerForAddress interface {
	CompileControlActionPlanForAddress(actionID string, params json.RawMessage, address uint8) (CompiledControlPlan, error)
}

// CoordinatedWriteStep is one field-level write selected by the trusted driver
// for a coordinated action. Param is the action parameter name (for example
// low_voltage/charge_voltage/float_voltage); Value is the target value in
// Forward and the baseline value in Rollback.
type CoordinatedWriteStep struct {
	Param string
	Value float64
}

// CoordinatedPlan is the driver-owned field ordering for a coordinated
// action. Forward contains only fields whose target differs from baseline, in
// safe write order. Rollback is Forward reversed with baseline values; the
// worker still filters it with ControlActionCoordinatedCompiler.RollbackControlActionCoordinated.
type CoordinatedPlan struct {
	Forward  []CoordinatedWriteStep
	Rollback []CoordinatedWriteStep
}

// CoordinatedFieldOutcome is the public, per-field outcome reported in
// result_detail.fields. Values are declared below as CoordinatedField*.
type CoordinatedFieldOutcome struct {
	Param   string
	Outcome string
}

// CoordinatedOutcome / field / rollback string constants are the stable wire
// values shared by the driver evaluator, coordinator worker and API result.
const (
	CoordinatedOutcomeSucceeded  = "succeeded"
	CoordinatedOutcomeRolledBack = "rolled_back"
	CoordinatedOutcomePartial    = "partial"
	CoordinatedOutcomeFailed     = "failed"
	CoordinatedOutcomeUnknown    = "unknown"

	CoordinatedRollbackNone       = "none"
	CoordinatedRollbackComplete   = "complete"
	CoordinatedRollbackIncomplete = "incomplete"

	CoordinatedFieldApplied         = "applied"
	CoordinatedFieldUnchanged       = "unchanged"
	CoordinatedFieldRejected        = "rejected"
	CoordinatedFieldNotApplied      = "not_applied"
	CoordinatedFieldRolledBack      = "rolled_back"
	CoordinatedFieldRollbackFailed  = "rollback_failed"
	CoordinatedFieldExternalChanged = "external_changed"
	CoordinatedFieldUnknown         = "unknown"
)

// CoordinatedExecutionState carries only observed/proven facts about the
// forward and rollback child executions. Worker precedence matters:
// ForwardAttempted contains fields whose write child has a surviving
// command_attempts row with published_at non-empty (created/queued only
// children are excluded); Compensation is true only when at least one
// rollback write child has a physical attempt.
type CoordinatedExecutionState struct {
	ForwardAttempted  []string
	ForwardSucceeded  []string
	ForwardFailed     []string
	RollbackAttempted []string
	RollbackSucceeded []string
	Compensation      bool
	FailureCause      string
}

// CoordinatedVerdict is the driver-evaluated final classification for a
// coordinated parent command. Observed is the final safe HEEP1 projection
// (nil when no readable snapshot exists).
type CoordinatedVerdict struct {
	Outcome  string
	Fields   []CoordinatedFieldOutcome
	Rollback string
	Observed []SensorData
	Message  string
}

// ControlActionCoordinatedCompiler is implemented by drivers that own a
// coordinated_sequence action. All methods are pure, server-side functions:
// they never read the database, caches or network. Baseline/observed inputs
// are the driver's own safe HEEP1 SensorData projection.
type ControlActionCoordinatedCompiler interface {
	// ValidateControlActionCoordinated is a pure parameter check executed
	// before Create persists any row or touches the device.
	ValidateControlActionCoordinated(actionID string, params json.RawMessage) error
	// CompileControlActionCoordinated is called after a fresh baseline read;
	// it validates the target again and returns the safe Forward/Rollback
	// field order.
	CompileControlActionCoordinated(actionID string, params json.RawMessage, observed []SensorData) (CoordinatedPlan, error)
	// RollbackControlActionCoordinated returns only Forward ∩ forwardAttempted
	// fields whose current observed value differs from baseline, in reverse
	// Forward order. Untried and non-managed fields are never returned.
	RollbackControlActionCoordinated(actionID string, params json.RawMessage, plan CoordinatedPlan, forwardAttempted []string, observed []SensorData) ([]CoordinatedWriteStep, error)
	// EvaluateControlActionCoordinated classifies the parent result from the
	// final fresh readback and the worker's execution state using the T/A
	// transaction scope (see scheme §6.5).
	EvaluateControlActionCoordinated(actionID string, params json.RawMessage, baseline, observed []SensorData, plan CoordinatedPlan, state CoordinatedExecutionState) (CoordinatedVerdict, error)
}

// ControlActionVerifier is the trusted, action-specific interpretation of a
// successful ChannelCmdV2 Final.  It is intentionally separate from
// ParseData: a setter's ACK or readback is not a sensor sample.  Future set
// actions must implement this interface; read actions may use the driver's
// existing ParseData fallback while they remain pure reads.
//
// The returned projection is safe to persist as verified_result.  Raw control
// frames remain confined to the transport boundary.
type ControlActionVerifier interface {
	VerifyControlAction(actionID string, params json.RawMessage, raw []byte) ([]SensorData, error)
}

// ControlActionAddressVerifier is the verification counterpart of
// ControlActionAddressCompiler.  It binds a response to the EdgeDevice that
// originated the request, rather than accepting a valid frame from another
// addressed device sharing the same channel.
type ControlActionAddressVerifier interface {
	VerifyControlActionForAddress(actionID string, params json.RawMessage, raw []byte, address uint8) ([]SensorData, error)
}

// SettingSpec is the presentation contract between a driver action and the
// device settings page. It does not carry executable logic.
type SettingSpec struct {
	Group      string         `json:"group"`                 // output|battery|switch|maintenance|protection|system|identity
	ReadAction string         `json:"read_action,omitempty"` // action that returns the current values; empty falls back to write_→read_
	Fields     []SettingField `json:"fields"`
}

type SettingField struct {
	Param          string `json:"param"`
	Label          string `json:"label,omitempty"`
	Description    string `json:"description,omitempty"`
	ReadbackSensor string `json:"readback_sensor,omitempty"`
	Unit           string `json:"unit,omitempty"`
	Precision      uint8  `json:"precision,omitempty"`
	// Scale/Offset 把设备回读的物理值换算回动作参数：param = (readback - Offset) / Scale。
	// 省略 Scale 视为 1；嘉佰达的 0.1/0.01 倍率与温度偏移通过它表达。
	Scale       float64           `json:"scale,omitempty"`
	Offset      float64           `json:"offset,omitempty"`
	Hint        string            `json:"hint,omitempty"`
	Options     []SettingOption   `json:"options,omitempty"`
	EnabledWhen *SettingCondition `json:"enabled_when,omitempty"`
}

type SettingOption struct {
	Value       string `json:"value"`
	Label       string `json:"label"`
	Description string `json:"description,omitempty"`
}

// SettingCondition enables a field only when the named readback sensor equals
// the expected string value (for example eeprom_battery_type == USER).
type SettingCondition struct {
	ReadbackSensor string `json:"readback_sensor"`
	Equals         string `json:"equals"`
}
