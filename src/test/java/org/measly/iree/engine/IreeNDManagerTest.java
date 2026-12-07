package org.measly.iree.engine;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import ai.djl.ndarray.NDArray;
import ai.djl.ndarray.NDManager;
import ai.djl.ndarray.types.DataType;
import ai.djl.ndarray.types.Shape;
import java.nio.ByteBuffer;
import java.util.Map;
import org.junit.jupiter.api.Test;

/**
 * GHSA-cqqg-r2fh-7jjm: the byte count for a tensor was computed as {@code elements * width} in
 * 32-bit {@code int}, so a crafted shape wrapped it to a small or negative value. The undersized
 * buffer then passed validation and reached the native side carrying a shape far larger than
 * its backing memory. Each case here must now throw instead of producing an array.
 */
class IreeNDManagerTest {

    @Test
    void rejectsByteCountThatWrapsToZero() {
        // FLOAT32 (4 bytes) * 2^30 == 2^32, which wraps int32 to exactly 0: an empty buffer
        // would otherwise satisfy the size check.
        assertOverflowRejected(ByteBuffer.allocateDirect(0), new Shape(1L << 30), DataType.FLOAT32);
    }

    @Test
    void rejectsByteCountThatWrapsToSmallPositive() {
        // FLOAT32 * (2^30 + 4) wraps to 16, so a 16-byte buffer would pass for a ~4 GiB tensor.
        assertOverflowRejected(
                ByteBuffer.allocateDirect(16), new Shape((1L << 30) + 4), DataType.FLOAT32);
    }

    @Test
    void rejectsByteCountThatWrapsNegative() {
        // FLOAT32 * (2^29 + 1) wraps negative, and "remaining < negative" is never true.
        assertOverflowRejected(
                ByteBuffer.allocateDirect(16), new Shape((1L << 29) + 1), DataType.FLOAT32);
    }

    @Test
    void acceptsExactlySizedBuffer() {
        try (NDManager manager = IreeNDManager.getSystemManager().newSubManager()) {
            NDArray array =
                    manager.create(ByteBuffer.allocateDirect(16), new Shape(4), DataType.FLOAT32);
            assertEquals(16, array.toByteBuffer().remaining());
        }
    }

    @Test
    void rawDirectBufferReturnsBackingOnlyForFullDirectBuffer() {
        try (IreeNDManager manager =
                (IreeNDManager) IreeNDManager.getSystemManager().newSubManager()) {
            ByteBuffer full = ByteBuffer.allocateDirect(16);
            IreeNDArray fullArr = manager.wrap(full, new Shape(4), DataType.FLOAT32);
            assertSame(full, fullArr.rawDirectBuffer());

            ByteBuffer positioned = ByteBuffer.allocateDirect(16);
            positioned.position(4);
            IreeNDArray posArr = manager.wrap(positioned, new Shape(3), DataType.FLOAT32);
            assertNull(posArr.rawDirectBuffer());

            ByteBuffer limited = ByteBuffer.allocateDirect(16);
            limited.limit(8);
            IreeNDArray limArr = manager.wrap(limited, new Shape(2), DataType.FLOAT32);
            assertNull(limArr.rawDirectBuffer());

            IreeNDArray heapArr =
                    new IreeNDArray(manager, ByteBuffer.allocate(16), new Shape(4), DataType.FLOAT32);
            assertNull(heapArr.rawDirectBuffer());

            IreeNDArray nullArr = new IreeNDArray(manager, null, new Shape(4), DataType.FLOAT32);
            assertNull(nullArr.rawDirectBuffer());
        }
    }

    @Test
    void loadOptionsDefaultsAndSystemPropertyFallback() {
        IreeLoadOptions threeArg = new IreeLoadOptions("module.f", "local-sync", false);
        assertEquals(IreeLoadOptions.VMFB_LOAD_MODE_FILE, threeArg.vmfbLoadMode());
        assertFalse(threeArg.useMmap());

        IreeLoadOptions fromNull = IreeLoadOptions.from(null);
        assertNull(fromNull.entryPoint());
        assertEquals("local-sync", fromNull.device());
        assertFalse(fromNull.allowUnsafePaths());
        assertFalse(fromNull.useMmap());

        System.setProperty("iree.engine.vmfbLoadMode", "mmap");
        try {
            IreeLoadOptions propFallback = IreeLoadOptions.from(Map.of());
            assertTrue(propFallback.useMmap());
            IreeLoadOptions optionOverrides =
                    IreeLoadOptions.from(Map.of("vmfbLoadMode", "file"));
            assertFalse(optionOverrides.useMmap());
        } finally {
            System.clearProperty("iree.engine.vmfbLoadMode");
        }
    }

    private static void assertOverflowRejected(ByteBuffer data, Shape shape, DataType dataType) {
        try (NDManager manager = IreeNDManager.getSystemManager().newSubManager()) {
            assertThrows(ArithmeticException.class, () -> manager.create(data, shape, dataType));
        }
    }
}
