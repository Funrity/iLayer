package com.ilayer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class RuntimeStateTest {

    @Test
    fun fromCodeMapsEveryNativeState() {
        // Codes must match ilayer::RuntimeState in runtime.h.
        assertEquals(RuntimeState.NOT_INITIALIZED, RuntimeState.fromCode(0))
        assertEquals(RuntimeState.INITIALIZING, RuntimeState.fromCode(1))
        assertEquals(RuntimeState.READY, RuntimeState.fromCode(2))
        assertEquals(RuntimeState.SHUTTING_DOWN, RuntimeState.fromCode(3))
        assertEquals(RuntimeState.FAILED, RuntimeState.fromCode(4))
    }

    @Test
    fun unknownCodeIsTreatedAsUnavailable() {
        assertEquals(RuntimeState.UNAVAILABLE, RuntimeState.fromCode(-1))
        assertEquals(RuntimeState.UNAVAILABLE, RuntimeState.fromCode(99))
    }

    @Test
    fun buttonAvailabilityFollowsState() {
        val idle = RuntimeInfo(state = RuntimeState.NOT_INITIALIZED)
        assertTrue(idle.canInitialize)
        assertFalse(idle.canShutdown)

        val ready = RuntimeInfo(state = RuntimeState.READY)
        assertFalse(ready.canInitialize)
        assertTrue(ready.canShutdown)

        val failed = RuntimeInfo(state = RuntimeState.FAILED)
        assertTrue(failed.canInitialize)

        val unavailable = RuntimeInfo(state = RuntimeState.UNAVAILABLE)
        assertFalse(unavailable.canInitialize)
        assertFalse(unavailable.canShutdown)
    }

    @Test
    fun noActionWhileBusy() {
        val busy = RuntimeInfo(state = RuntimeState.READY, busy = true)
        assertFalse(busy.canInitialize)
        assertFalse(busy.canShutdown)
    }
}
