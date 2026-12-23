package com.mysteriumvpn.openvpn_dart

import de.blinkt.openvpn.core.StartLedger
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

internal class StartLedgerTest {
    private val oldConnection = Any()
    private val newConnection = Any()

    @Test
    fun ends_the_service_when_no_later_start_came() {
        val service = FakeService()
        val ledger = connected(service)

        assertTrue(ledger.end(service, ledger.release(oldConnection)))
        assertFalse(service.startRequested)
        assertEquals(listOf("stopSelfResult(1)", "stopForeground(true)"), service.calls)
    }

    /** The host app reconnects as soon as it sees the disconnect, before the old connection ends. */
    @Test
    fun keeps_the_service_for_a_start_android_has_queued() {
        val service = FakeService()
        val ledger = connected(service)
        service.issueStart()

        assertFalse(ledger.end(service, ledger.release(oldConnection)))
        assertTrue(service.startRequested)
        assertTrue(service.foreground)
    }

    /** onStartCommand already ran for it; only startOpenVPN registers its connection. */
    @Test
    fun keeps_the_service_for_a_start_delivered_but_not_yet_registered() {
        val service = FakeService()
        val ledger = connected(service)
        service.issueStart()
        service.startForeground()

        assertFalse(ledger.end(service, ledger.release(oldConnection)))
        assertEquals(listOf("stopSelfResult(1)"), service.calls)
    }

    /** The old connection's teardown can run after the reconnect has registered its own. */
    @Test
    fun a_connection_the_reconnect_replaced_ends_nothing() {
        val service = FakeService()
        val ledger = connected(service)
        ledger.register(newConnection, service.issueStart())

        assertEquals(StartLedger.STALE, ledger.release(oldConnection))
        assertEquals(2, ledger.release(newConnection))
    }

    /** end() runs on the main thread, so the start's onStartCommand comes after both calls. */
    @Test
    fun a_start_landing_between_its_two_calls_ends_up_in_the_foreground() {
        val service = FakeService()
        val ledger = connected(service)
        service.afterNextCall = { service.issueStart() }

        ledger.end(service, ledger.release(oldConnection))
        service.startForeground()

        assertFalse(service.crashed)
        assertTrue(service.startRequested)
        assertTrue(service.foreground)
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

    @Test
    fun a_kept_connection_ends_with_the_start_that_kept_it() {
        val service = FakeService()
        val ledger = connected(service)

        assertTrue(ledger.adopt(service.issueStart()))
        assertTrue(ledger.end(service, ledger.release(oldConnection)))
        assertEquals("stopSelfResult(2)", service.calls.first())
    }

    /** Otherwise the start would hold a foreground service with nothing left to stop it. */
    @Test
    fun a_start_cannot_keep_a_connection_that_has_ended() {
        val service = FakeService()
        val ledger = connected(service)
        val keeper = service.issueStart()
        ledger.end(service, ledger.release(oldConnection))

        assertFalse(ledger.adopt(keeper))
    }

    @Test
    fun an_always_visible_notification_keeps_the_service_running() {
        val service = FakeService()
        val ledger = connected(service)

        assertFalse(ledger.end(service, ledger.release(oldConnection), /* keepNotification = */ true))
        assertTrue(service.startRequested)
        assertEquals(listOf("stopForeground(false)"), service.calls)
    }

    /** Upstream's behaviour, kept for a revoke that reaches an instance that never connected. */
    @Test
    fun stops_unconditionally_before_any_connection() {
        val service = FakeService()
        service.issueStart()
        service.startForeground()
        val ledger = StartLedger()

        assertTrue(ledger.end(service, ledger.owner()))
        assertEquals("stopSelfResult(-1)", service.calls.first())
    }

    private fun connected(service: FakeService) = StartLedger().apply {
        register(oldConnection, service.issueStart())
        service.startForeground()
    }

    private fun StartLedger.end(service: FakeService, startId: Int) = end(service, startId, false)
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
