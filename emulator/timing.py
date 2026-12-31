"""Logical SYS time independent of host clocks and elapsed seconds on the player."""
from heapq import heappop, heappush
from itertools import count


class Clock:
    """Process simultaneous events in registration order."""

    def __init__(self):
        self.now = 0
        self._queue = []
        self._order = count()

    def schedule(self, when, callback):
        if not isinstance(when, int) or when < self.now:
            raise ValueError(f'Invalid event deadline {when}')
        heappush(self._queue, (when, next(self._order), callback))

    def advance_to(self, when):
        if not isinstance(when, int) or when < self.now:
            raise ValueError('Virtual time must increase monotonically')
        while self._queue and self._queue[0][0] <= when:
            self.now, _, callback = heappop(self._queue)
            callback()
        self.now = when

    @property
    def next_time(self):
        if not self._queue:
            raise RuntimeError('No scheduled events')
        return self._queue[0][0]

    def next_event(self):
        self.advance_to(self.next_time)


class SysTick:
    """24-bit counter. One internal clock cycle per model step."""
    ENABLE, TICKINT, CLKSOURCE = 1, 2, 4
    COUNTFLAG = 1 << 16
    MASK = 0xFFFFFF

    def __init__(self, clock, interrupt):
        self.clock = clock
        self.interrupt = interrupt
        self.ctrl = self.load = self._frozen = 0
        self.flag = False
        self.deadline = None
        self._generation = 0

    @property
    def current(self):
        if self.deadline is None:
            return self._frozen
        if self.clock.now == self._start:
            return self._frozen
        return self.deadline - self.clock.now

    def _arm(self, current):
        # Use the generation to identify canceled events in the queue
        # even after restarting with the same deadline.
        self._generation += 1
        generation = self._generation
        self._frozen = current
        self.deadline = None
        if not self.ctrl & self.ENABLE or not (current or self.load):
            return
        self._start = self.clock.now
        self.deadline = self._start + (current or self.load + 1)

        def expire():
            if self._generation != generation:
                return
            self.flag = True
            self._arm(0)
            if self.ctrl & self.TICKINT:
                self.interrupt()

        self.clock.schedule(self.deadline, expire)

    def read_ctrl(self):
        value = self.ctrl | (self.COUNTFLAG if self.flag else 0)
        self.flag = False
        return value

    def write_ctrl(self, value):
        if value & self.ENABLE and not value & self.CLKSOURCE:
            raise ValueError('External SysTick clock disconnected')
        was_enabled = self.ctrl & self.ENABLE
        self.ctrl = value & 7
        if was_enabled != self.ctrl & self.ENABLE:
            self._arm(self.current)

    def write_load(self, value):
        self.load = value & self.MASK
        # LOAD affects the next reload and preserves the current count.
        if self.ctrl & self.ENABLE and not self.current:
            self._arm(0)

    def clear(self):
        self.flag = False
        self._arm(0)
