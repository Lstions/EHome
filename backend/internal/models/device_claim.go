package models

import "time"

// DeviceClaim 是“待配网认领”的活跃记录：用户对本地发现的未配置设备发起认领后
// 落库，设备真实 Hello 上线（或取消/过期）后删除。
//
// 约束与语义：
//   - 表只存活跃认领；不存任何密钥（PSK/BLE key 在 link-psk.keys 与 device_ble_auth_keys）；
//   - node_id 唯一索引保证同一设备只有一个活跃认领；
//   - Status 不使用 gorm default tag（显式赋值 pending/dispatched），避免零值被静默回填；
//   - 认领不创建 nodes：Node 只由设备 Hello 或用户手动注册创建。
type DeviceClaim struct {
	ID             uint       `gorm:"primaryKey" json:"id"`
	NodeID         string     `gorm:"column:node_id;type:varchar(32);uniqueIndex;not null" json:"node_id"`
	Name           string     `gorm:"size:64" json:"name"`
	Status         string     `gorm:"size:16;index;not null" json:"status"`
	CreatedBy      uint       `gorm:"column:created_by" json:"created_by"`
	CreatedByName  string     `gorm:"column:created_by_name;size:64" json:"created_by_name"`
	BundleIssuedAt *time.Time `gorm:"column:bundle_issued_at" json:"bundle_issued_at"`
	DispatchedAt   *time.Time `gorm:"column:dispatched_at" json:"dispatched_at"`
	ExpiresAt      time.Time  `gorm:"column:expires_at;index" json:"expires_at"`
	CreatedAt      time.Time  `json:"created_at"`
	UpdatedAt      time.Time  `json:"-"`
}

// TableName 显式固定表名，避免 GORM 复数化改名把已有数据留在旧表。
func (DeviceClaim) TableName() string { return "device_claims" }
