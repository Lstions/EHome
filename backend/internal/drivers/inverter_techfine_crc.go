package drivers

// crc16XMODEM 计算 CRC-16/XMODEM：多项式 0x1021，初值 0x0000，输入/输出不反转，异或值 0x0000。
func crc16XMODEM(data []byte) uint16 {
	crc := uint16(0)
	for _, b := range data {
		crc ^= uint16(b) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = (crc << 1) ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

// techfineSettingFrame 按「ASCII 负载 + 2 字节 CRC-16/XMODEM（高字节在前）+ CR」拼一条设置帧。
//
// 协议 V0.5 只写了 <crc16> 占位，未说明线上编码。同平台的公开实现
// （esphome-easun-smt-iii，协议 V05 同源）与 2026-12-16 真机写入实测都表明 CRC 是
// 2 个原始字节而不是 4 位 ASCII 十六进制：旧实现发 "%04X" 时设备对所有写帧都不回 ACK。
// 修正后真机 set_switch_backlight 等写动作可收到 ACK 并通过 HEEP1 回读校验。
func techfineSettingFrame(payload string) []byte {
	crc := crc16XMODEM([]byte(payload))
	frame := make([]byte, 0, len(payload)+3)
	frame = append(frame, payload...)
	frame = append(frame, byte(crc>>8), byte(crc))
	frame = append(frame, '\r')
	return frame
}
