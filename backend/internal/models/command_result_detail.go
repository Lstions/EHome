package models

import (
	"encoding/json"
	"strings"
)

// result_detail 是父命令的安全结果投影（设计文档 §7.3.3）。
// 只保存字段级结论、人可读说明与安全回读，不保存原始协议帧/响应字节。

const (
	ResultOutcomeSucceeded  = "succeeded"
	ResultOutcomeRolledBack = "rolled_back"
	ResultOutcomePartial    = "partial"
	ResultOutcomeFailed     = "failed"
	ResultOutcomeUnknown    = "unknown"
)

const (
	ResultFieldApplied         = "applied"
	ResultFieldUnchanged       = "unchanged"
	ResultFieldRejected        = "rejected"
	ResultFieldNotApplied      = "not_applied"
	ResultFieldRolledBack      = "rolled_back"
	ResultFieldRollbackFailed  = "rollback_failed"
	ResultFieldExternalChanged = "external_changed"
	ResultFieldUnknown         = "unknown"
)

const (
	ResultRollbackNone       = "none"
	ResultRollbackComplete   = "complete"
	ResultRollbackIncomplete = "incomplete"
)

// ResultFieldOutcome 是单个参数字段的最终结果。
type ResultFieldOutcome struct {
	Param   string `json:"param"`
	Outcome string `json:"outcome"`
}

// ResultReadback 是最终安全回读投影，字段形状与 VerifiedSensorValue 一致。
type ResultReadback struct {
	Name        string  `json:"name"`
	Value       float64 `json:"value"`
	Unit        string  `json:"unit,omitempty"`
	StringValue string  `json:"string_value,omitempty"`
}

// ResultDetail 是写入 command_executions.result_detail_json 的安全结果形状。
type ResultDetail struct {
	Outcome  string               `json:"outcome"`
	Message  string               `json:"message,omitempty"`
	Fields   []ResultFieldOutcome `json:"fields"`
	Rollback string               `json:"rollback"`
	Readback []ResultReadback     `json:"readback,omitempty"`
}

// MarshalJSON 保证 fields 始终是数组、rollback 始终有有效取值；
// 空 readback 不输出，避免前端把“未读到”误当成“读到空列表”。
func (d ResultDetail) MarshalJSON() ([]byte, error) {
	type alias ResultDetail
	if d.Fields == nil {
		d.Fields = []ResultFieldOutcome{}
	}
	if d.Rollback == "" {
		d.Rollback = ResultRollbackNone
	}
	return json.Marshal(alias(d))
}

// MarshalResultDetailJSON 把安全投影编码为 result_detail_json 列字符串。
func MarshalResultDetailJSON(detail ResultDetail) (string, error) {
	raw, err := json.Marshal(detail)
	if err != nil {
		return "", err
	}
	return string(raw), nil
}

// ParseResultDetailJSON 解析已持久化的安全投影。
// 空值、非法 JSON 或非对象 JSON 一律按“无投影”处理（fail-closed）。
func ParseResultDetailJSON(raw string) (ResultDetail, bool) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || !strings.HasPrefix(trimmed, "{") || !json.Valid([]byte(trimmed)) {
		return ResultDetail{}, false
	}
	var detail ResultDetail
	if err := json.Unmarshal([]byte(trimmed), &detail); err != nil {
		return ResultDetail{}, false
	}
	return detail, true
}

// safeResultDetailRaw 返回可对外暴露的对象 JSON；旧行/空值/非法值回退为空对象。
func safeResultDetailRaw(raw string) json.RawMessage {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" || !strings.HasPrefix(trimmed, "{") || !json.Valid([]byte(trimmed)) {
		return json.RawMessage("{}")
	}
	return json.RawMessage(trimmed)
}
