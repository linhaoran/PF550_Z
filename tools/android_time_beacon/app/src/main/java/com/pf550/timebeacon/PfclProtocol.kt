package com.pf550.timebeacon

import java.util.TimeZone

/**
 * Builds the 11-byte PFCL payload for BLE Manufacturer Specific Data (Company ID 0xFFFF):
 *   [0..3]  ASCII "PFCL" (0x50 0x46 0x43 0x4C)
 *   [4..7]  uint32 LE UTC Unix epoch seconds
 *   [8]     int8 tz_qhr (15-min offset units, e.g. UTC+8 = +32 = 0x20, range -48..+56)
 *   [9..10] uint16 LE CRC-16/CCITT-FALSE over bytes [0..8]
 */
object PfclProtocol {
    const val COMPANY_ID = 0xFFFF
    const val PAYLOAD_LEN = 11

    fun crc16CcittFalse(data: ByteArray, length: Int = data.size): Int {
        var crc = 0xFFFF
        for (i in 0 until length) {
            crc = crc xor ((data[i].toInt() and 0xFF) shl 8)
            repeat(8) {
                crc = if ((crc and 0x8000) != 0) {
                    ((crc shl 1) xor 0x1021) and 0xFFFF
                } else {
                    (crc shl 1) and 0xFFFF
                }
            }
        }
        return crc
    }

    fun buildPayload(nowMs: Long = System.currentTimeMillis()): ByteArray {
        val unixS = nowMs / 1000L
        val tzQhr = (TimeZone.getDefault().getOffset(nowMs) / 900_000).coerceIn(-48, 56)

        val buf = ByteArray(PAYLOAD_LEN)
        buf[0] = 'P'.code.toByte()
        buf[1] = 'F'.code.toByte()
        buf[2] = 'C'.code.toByte()
        buf[3] = 'L'.code.toByte()

        // uint32 LE UTC timestamp
        buf[4] = (unixS and 0xFFL).toByte()
        buf[5] = ((unixS ushr 8) and 0xFFL).toByte()
        buf[6] = ((unixS ushr 16) and 0xFFL).toByte()
        buf[7] = ((unixS ushr 24) and 0xFFL).toByte()

        // int8 timezone quarter-hours
        buf[8] = tzQhr.toByte()

        // uint16 LE CRC-16/CCITT-FALSE over [0..8]
        val crc = crc16CcittFalse(buf, 9)
        buf[9] = (crc and 0xFF).toByte()
        buf[10] = ((crc ushr 8) and 0xFF).toByte()
        return buf
    }

    fun toHex(bytes: ByteArray): String =
        bytes.joinToString(" ") { "%02X".format(it.toInt() and 0xFF) }
}
