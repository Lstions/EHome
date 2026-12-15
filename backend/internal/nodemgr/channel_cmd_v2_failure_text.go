package nodemgr

// channel_cmd_v2_failure_text.go —— 节点侧失败错误码的人可读化。
//
// 为什么需要（2026-12-15 生产缺陷）：handler 只把 error_code 塞进 inbox payload，
// FailureDetail 为空，于是自动化审计 detail 落到「未记录判定原因」。现场看到的就是
// 「页面显示失败、设备其实已开关」—— 1005 是最终响应超出节点上限（写步骤已经执行），
// 与「设备没动」处置完全不同，必须让人一眼分清。
//
// 码表来源：esp32-collector/components/msg_handler/handler_channel_cmd_v2.c 的
// V2_ERR_*、components/bus_worker/bus_worker.c 里 rx_task/complete_control 的码
// （单步 0x01/0x02/0x03、final 队列溢出 0x1005、步骤级 0x1100/0x1200/0x1300/0x1400），
// 以及 bus_worker 把 esp_err_t 直接强转进 error_code 的码（ESP-IDF：0x101..0x109，
// ESP_FAIL=-1 强转后为 0xFFFFFFFF）。新增固件码时在这里补一行；**未识别的码保留
// 原数字**（宁可显示 0x....，也不能让现场证据丢失）。

import (
	"fmt"

	"ehome/backend/pkg/frame"
)

// 节点 complete_control 的步骤级错误码基址（bus_worker.c 的 execute_uart_batch）。
// 实际码 = 基址 + step，step 从 0 起（通信协议按 0 计步，日志里也是 0）。
const (
	channelCmdV2StepPlanBase   uint32 = 0x1100 // 步骤 plan 描述非法
	channelCmdV2StepTxBase     uint32 = 0x1200 // 步骤发送失败（总线写）
	channelCmdV2StepEncodeBase uint32 = 0x1300 // 步骤响应超出节点组装缓冲
	channelCmdV2StepRXTimeout  uint32 = 0x1400 // 步骤等待响应超时
)

// channelCmdV2FailureText 把节点回传的 error_code 翻成一句人能读的原因。
//
// 句尾一律带 (error_code=...)：自动化 detail 与通知里必须能直接与执行记录、
// 固件串口日志对码，不允许用户去猜「这句中文对应哪个码」。
func channelCmdV2FailureText(code uint32) string {
	switch code {
	case 0:
		return "节点拒绝执行但未给出错误码（success=false 且 error_code=0）"
	case 0x0001:
		return "节点等待设备响应超时（单步 V2 命令未收到回复）（error_code=0x01）"
	case 0x0002:
		return "节点接收缓冲溢出，响应被丢弃（error_code=0x02）"
	case 0x0003:
		return "设备响应过短，未读满声明的长度（error_code=0x03）"
	case 0x0004:
		return "通道不可用：节点侧没有该通道的运行时上下文（通道可能已被删除或未启动）（error_code=4）"
	case 1001:
		return "节点不支持该命令（error_code=1001 V2_ERR_UNSUPPORTED）"
	case 1002:
		return "命令帧格式非法，节点拒绝解析（error_code=1002 V2_ERR_MALFORMED）"
	case 1003:
		return "控制槽位冲突，命令被拒绝（error_code=1003 V2_ERR_COLLISION）"
	case 1004:
		return "节点忙，命令被拒绝（error_code=1004 V2_ERR_BUSY）"
	case 1005:
		return "节点最终响应超过 128 字节上限被整条丢弃，写入步骤可能已经执行（error_code=1005 V2_ERR_FINAL_OVERFLOW）"
	case 1006:
		return "命令在节点侧已过期，未执行（error_code=1006 V2_ERR_EXPIRED）"
	case 1007:
		return "命令被节点挂起或配置变更打断（可能尚未执行）（error_code=1007）"
	case 0x1000:
		return "批次执行失败，节点未细分原因（error_code=0x1000）"
	case 0x1005:
		return "节点 final 队列的最终回执超过 256 字节上限被丢弃，写入步骤可能已经执行（error_code=0x1005，非十进制 1005）"
	case 0xFFFFFFFF:
		return "节点总线/驱动内部失败（ESP_FAIL，error_code=0xFFFFFFFF）"
	case 0x0101:
		return "节点内存不足（ESP_ERR_NO_MEM，error_code=0x101）"
	case 0x0102:
		return "节点接口参数非法（ESP_ERR_INVALID_ARG，error_code=0x102）"
	case 0x0103:
		return "节点当前状态不允许该操作（ESP_ERR_INVALID_STATE，error_code=0x103）"
	case 0x0104:
		return "节点缓冲区大小/长度非法（ESP_ERR_INVALID_SIZE，error_code=0x104）"
	case 0x0105:
		return "节点未找到目标资源（ESP_ERR_NOT_FOUND，error_code=0x105）"
	case 0x0106:
		return "节点不支持该操作（ESP_ERR_NOT_SUPPORTED，error_code=0x106）"
	case 0x0107:
		return "节点操作超时（ESP_ERR_TIMEOUT，error_code=0x107）"
	case 0x0108:
		return "节点收到格式非法的响应（ESP_ERR_INVALID_RESPONSE，error_code=0x108）"
	case 0x0109:
		return "节点响应 CRC 校验失败（ESP_ERR_INVALID_CRC，error_code=0x109）"
	case 0xFFFF:
		return "节点待响应队列已满，命令未执行（error_code=0xFFFF）"
	}
	steps := uint32(frame.ChannelCmdV2MaxBatchSteps)
	stepLabel := func(base uint32) string {
		index := code - base
		return fmt.Sprintf("批次第 %d 步（step %d）", index+1, index)
	}
	switch {
	case code >= channelCmdV2StepPlanBase && code < channelCmdV2StepPlanBase+steps:
		return stepLabel(channelCmdV2StepPlanBase) + fmt.Sprintf("的 plan 描述非法，整条计划未执行（error_code=0x%04X）", code)
	case code >= channelCmdV2StepTxBase && code < channelCmdV2StepTxBase+steps:
		return stepLabel(channelCmdV2StepTxBase) + fmt.Sprintf("发送失败（总线写错误），后续步骤未执行（error_code=0x%04X）", code)
	case code >= channelCmdV2StepEncodeBase && code < channelCmdV2StepEncodeBase+steps:
		return stepLabel(channelCmdV2StepEncodeBase) + fmt.Sprintf("的响应超出节点 256 字节组装缓冲，整条计划失败（error_code=0x%04X）", code)
	case code >= channelCmdV2StepRXTimeout && code < channelCmdV2StepRXTimeout+steps:
		return stepLabel(channelCmdV2StepRXTimeout) + fmt.Sprintf("等待串口响应超时，后续步骤未执行（error_code=0x%04X）", code)
	}
	return fmt.Sprintf("节点未识别的错误码 %d（0x%04X）", code, code)
}
