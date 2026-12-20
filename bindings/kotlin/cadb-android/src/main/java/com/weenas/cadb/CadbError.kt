// SPDX-License-Identifier: MIT
package com.weenas.cadb

/** cadb_err_t codes, mirroring include/cadb/types.h. */
public enum class CadbError(public val code: Int) {
    OK(0),
    INVALID_ARGUMENT(1),
    NO_MEMORY(2),
    IO(3),
    TIMEOUT(4),
    CANCELLED(5),
    PROTOCOL(6),
    AUTH(7),
    NOT_SUPPORTED(8),
    INSTALL(9),
    INTERNAL(10),
    COMMAND_FAILED(11),
    BUSY(12),
    PERMISSION_DENIED(13),
    ;

    public companion object {
        public fun fromCode(code: Int): CadbError =
            entries.firstOrNull { it.code == code } ?: INTERNAL
    }
}

public class CadbException(
    public val error: CadbError,
    message: String = "cadb error ${error.code} (${error.name})",
) : Exception(message)

internal fun checkCadb(code: Int) {
    if (code != CadbError.OK.code) {
        throw CadbException(CadbError.fromCode(code))
    }
}
