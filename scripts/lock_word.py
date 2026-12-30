"""Full-width queued lock observations at one stopped-CPU cut."""
import memory_evidence as E

HELD = (1 << 21) | 1


def valid(word):
    depth = (word >> 21) & 63
    tail = (word >> 8) & 255
    arrival = word >> 27
    unpublished = (arrival - (word >> 16)) & 31
    known = (word & 1) + ((word >> 1) & 1) + bool(tail)
    return word == 0 or (0 < word < 1 << 32 and not word & 0xfc and
                         1 <= depth <= 32 and tail <= 128 and depth >= known + unpublished)


def has_owner(word):
    """A stopped lock may have reservations or linked waiters as well as an owner."""
    return type(word) is int and valid(word) and bool(word & 1)


def owned(word, reason):
    """A reserved gap is busy but cannot excuse a torn protected update."""
    E.require(valid(word), reason)
    return word & 1
