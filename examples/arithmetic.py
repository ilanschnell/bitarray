"""
Bitarray pairs naturally with integer arithmetic coding (renormalization).
Instead of storing a massive Decimal or a slow Python list[int] of 0s and 1s,
bitarray packs compressed bits tightly into C-backed memory buffers.

To output a real bitstream, the encoder uses 32-bit integer arithmetic
by default and E1/E2/E3 scaling (renormalization):

    E1 (Lower half):
        When high < 0.5, output 0 (plus any pending 1s
        from previous E3 scalings) and double the interval.

    E2 (Upper half):
        When low >= 0.5, output 1 (plus any pending 0s) and
        shift/double the interval.

    E3 (Middle straddle):
        When 0.25 <= low < 0.5 <= high < 0.75, increment a `pending`
        counter and zoom into the middle half so the interval doesn't
        become too narrow for the fixed precision.
"""
from collections import Counter

from bitarray import bitarray


class BitArithmeticCoder:

    def __init__(self, frequencies: dict[str, int], precision_bits: int = 32):
        self.bits = precision_bits
        self.full = 1 << precision_bits                 # 1.0
        self.half = self.full >> 1                      # 0.5
        self.quarter = self.half >> 1                   # 0.25
        self.three_quarters = self.half + self.quarter  # 0.75
        self.mask = self.full - 1

        # Build integer cumulative frequency table
        self.total = sum(frequencies.values())
        self.cum_freq: dict[str, tuple[int, int]] = {}
        cum = 0
        for sym, count in frequencies.items():
            self.cum_freq[sym] = (cum, cum + count)
            cum += count

    def encode(self, message: str) -> bitarray:
        low = 0
        high = self.full - 1
        pending = 0
        out = bitarray()

        def emit_bit(bit: int):
            nonlocal pending
            out.append(bit)
            # Flush any straddled (E3) opposite bits
            if pending > 0:
                out.extend(bitarray([not bit]) * pending)
                pending = 0

        for sym in message:
            span = high - low + 1
            sym_low, sym_high = self.cum_freq[sym]
            high = low + (span * sym_high) // self.total - 1
            low = low + (span * sym_low) // self.total

            # Renormalize interval
            while True:
                if high < self.half:
                    emit_bit(0)
                    low = low << 1
                    high = (high << 1) | 1
                elif low >= self.half:
                    emit_bit(1)
                    low = (low - self.half) << 1
                    high = ((high - self.half) << 1) | 1
                elif low >= self.quarter and high < self.three_quarters:
                    pending += 1
                    low = (low - self.quarter) << 1
                    high = ((high - self.quarter) << 1) | 1
                else:
                    break

        # Final disambiguation bits so the decoder lands inside [low, high]
        pending += 1
        emit_bit(0 if low < self.quarter else 1)
        return out

    def decode(self, bits: bitarray, length: int) -> str:
        low = 0
        high = self.full - 1
        value = 0
        bit_idx = 0

        def next_bit() -> int:
            nonlocal bit_idx
            if bit_idx < len(bits):
                b = bits[bit_idx]
                bit_idx += 1
                return b
            return 0  # Zero-pad after stream ends

        # Prime the initial 32-bit window
        for _ in range(self.bits):
            value = (value << 1) | next_bit()

        decoded = []
        for _ in range(length):
            span = high - low + 1
            # Map current value back to cumulative frequency scale
            scaled = ((value - low + 1) * self.total - 1) // span

            for sym, (sym_low, sym_high) in self.cum_freq.items():
                if sym_low <= scaled < sym_high:
                    decoded.append(sym)
                    high = low + (span * sym_high) // self.total - 1
                    low = low + (span * sym_low) // self.total
                    break

            # Mirror the encoder's exact renormalization steps
            while True:
                if high < self.half:
                    low = low << 1
                    high = (high << 1) | 1
                    value = ((value << 1) | next_bit()) & self.mask
                elif low >= self.half:
                    low = (low - self.half) << 1
                    high = ((high - self.half) << 1) | 1
                    value = (((value - self.half) << 1) | next_bit()) & \
                        self.mask
                elif low >= self.quarter and high < self.three_quarters:
                    low = (low - self.quarter) << 1
                    high = ((high - self.quarter) << 1) | 1
                    value = (((value - self.quarter) << 1) | next_bit()) & \
                        self.mask
                else:
                    break

        return "".join(decoded)


if __name__ == "__main__":
    text = "ABRACADABRA" * 100
    freqs = Counter(text)

    coder = BitArithmeticCoder(freqs)
    encoded = coder.encode(text)
    decoded_text = coder.decode(encoded, len(text))

    assert decoded_text == text
    print("Original size:   %d bits (%s bytes)" % (len(text) * 8, len(text)))
    print("Compressed size: %d bits (%s bytes)" % (len(encoded),
                                                   len(encoded.tobytes())))
    print("Bit preview:     %s..." % encoded[:48].to01())
