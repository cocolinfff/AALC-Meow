package io.github.aalc.android.daemon

import android.content.Context
import android.os.Parcel
import android.os.Process
import android.util.Log
import kotlin.system.exitProcess

/**
 * Shizuku UserService entry point (shell UID 2000).
 *
 * Shizuku v13 tries the `(Context)` constructor first and falls back to the
 * no-arg one on older servers. The class must be an IBinder, which it is via
 * the inherited [AalcDaemonServiceImpl] AIDL stub.
 *
 * There is intentionally no root variant: the MVP runs Shizuku only.
 */
class AalcShizukuUserService : AalcDaemonServiceImpl {

    constructor() : super(null)

    constructor(context: Context) : super(context)

    /**
     * Shizuku uses a reserved transaction (above the AIDL range) to tear down a
     * user service. Handle both known codes, run the normal cleanup and then
     * exit the process directly — no main Looper / Handler round-trip, which
     * may not be pumping while a binder call is in flight.
     */
    override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
        if (code == SHIZUKU_DESTROY_TRANSACTION || code == SHIZUKU_DESTROY_TRANSACTION_LEGACY) {
            Log.i(TAG, "Shizuku destroy transaction $code received, cleaning up")
            try {
                destroy()
            } catch (t: Throwable) {
                Log.w(TAG, "destroy from Shizuku failed", t)
            }
            Log.i(TAG, "exiting user service process pid=${Process.myPid()}")
            exitProcess(0)
        }
        return super.onTransact(code, data, reply, flags)
    }

    companion object {
        private const val TAG = "AalcShizuku"

        // Shizuku calls the wire transaction 16777115 (AIDL declares 16777114;
        // the generated stub adds IBinder.FIRST_CALL_TRANSACTION = 1).
        private const val SHIZUKU_DESTROY_TRANSACTION = 16777115
        private const val SHIZUKU_DESTROY_TRANSACTION_LEGACY = 16777114
    }
}
