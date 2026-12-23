package com.mysteriumvpn.openvpn_dart

import de.blinkt.openvpn.core.StartLedger
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

internal class StartLedgerTest {

    @Test
    fun ends_the_service_when_no_later_start_came() {
        val service = FakeService()
        val ledger = connected(service)

        assertTrue(ledger.end(service))
        assertFalse(service.startRequested)
        assertEquals(listOf("stopSelfResult(1)", "stopForeground(true)"), service.calls)
    }

    /** The host app reconnects as soon as it sees the disconnect, before the old connection ends. */
    @Test
    fun keeps_the_service_for_a_start_android_has_queued() {
        val service = FakeService()
        val ledger = connected(service)
        service.issueStart()

        assertFalse(ledger.end(service))
        assertTrue(service.startRequested)
        assertTrue(service.foreground)
    }

    /** onStartCommand already ran for it; only startOpenVPN takes the service over. */
    @Test
    fun keeps_the_service_for_a_start_delivered_but_not_yet_taken_over() {
        val service = FakeService()
        val ledger = connected(service)
        service.issueStart()
        service.startForeground()

        assertFalse(ledger.end(service))
        assertTrue(service.startRequested)
        assertEquals(listOf("stopSelfResult(1)"), service.calls)
    }

    @Test
    fun a_start_landing_between_its_two_calls_does_not_crash() {
        val service = FakeService()
        val ledger = connected(service)
        service.afterNextCall = { service.issueStart() }

        ledger.end(service)

        assertFalse(service.crashed)
        assertTrue(service.startRequested)
    }

    /** Proves the fake can see the field crash, so the test above is not vacuous. */
    @Test
    fun the_upstream_order_crashes_on_that_start() {
        val service = FakeService()
        connected(service)

        service.stopForeground(true)
        service.issueStart()
        service.stopSelfResult(-1)

        assertTrue(service.crashed)
    }

    /** A start that left the running connection alone owns it from then on. */
    @Test
    fun a_kept_connection_ends_with_the_start_that_kept_it() {
        val service = FakeService()
        val ledger = connected(service)
        ledger.takeOver(service.issueStart())

        assertTrue(ledger.end(service))
        assertEquals("stopSelfResult(2)", service.calls.first())
    }

    @Test
    fun an_always_visible_notification_keeps_the_service_running() {
        val service = FakeService()
        val ledger = connected(service)

        assertFalse(ledger.end(service, /* keepNotification = */ true))
        assertTrue(service.startRequested)
        assertEquals(listOf("stopForeground(false)"), service.calls)
    }

    /** Upstream's behaviour, kept for a revoke that reaches an instance that never connected. */
    @Test
    fun stops_unconditionally_before_any_take_over() {
        val service = FakeService()
        service.issueStart()
        service.startForeground()

        assertTrue(StartLedger().end(service))
        assertEquals("stopSelfResult(-1)", service.calls.first())
    }

    private fun connected(service: FakeService) = StartLedger().apply {
        takeOver(service.issueStart())
        service.startForeground()
    }

    private fun StartLedger.end(service: FakeService) = end(service, false)
}

/** Android's rules for a service started with startForegroundService(). */
private class FakeService : StartLedger.Host {
    private var lastStartId = 0
    private var foregroundDue = false
    var startRequested = false
        private set
    var foreground = false
        private set

    /** Stopped while a start was still owed its startForeground(). */
    var crashed = false
        private set
    var afterNextCall: (() -> Unit)? = null
    val calls = mutableListOf<String>()

    fun issueStart(): Int {
        startRequested = true
        if (!foreground) foregroundDue = true
        return ++lastStartId
    }

    fun startForeground() {
        foreground = true
        foregroundDue = false
    }

    override fun stopSelfResult(startId: Int): Boolean {
        calls += "stopSelfResult($startId)"
        val stopped = startId < 0 || startId == lastStartId
        if (stopped) {
            startRequested = false
            if (foregroundDue) crashed = true
        }
        runHook()
        return stopped
    }

    override fun stopForeground(removeNotification: Boolean) {
        calls += "stopForeground($removeNotification)"
        foreground = false
        runHook()
    }

    private fun runHook() {
        val hook = afterNextCall ?: return
        afterNextCall = null
        hook()
    }
}
