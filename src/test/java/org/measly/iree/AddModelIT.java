package org.measly.iree;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;

import ai.djl.Model;
import ai.djl.ndarray.NDArray;
import ai.djl.ndarray.NDArrayAdapter;
import ai.djl.ndarray.NDList;
import ai.djl.ndarray.NDManager;
import ai.djl.ndarray.types.DataType;
import ai.djl.ndarray.types.Shape;
import ai.djl.ndarray.types.SparseFormat;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Map;
import org.junit.jupiter.api.Test;
import org.measly.iree.engine.IreeSymbolBlock;

/** The walking-skeleton gate: add.vmfb through a real DJL Model. */
class AddModelIT {

    @Test
    void runsAddThroughDjl() throws Exception {
        Path modelDir = Paths.get("src/test/resources/models");

        try (Model model = Model.newInstance("add", "IREE")) {
            model.load(modelDir, "add", Map.of("entryPoint", "module.add"));

            try (NDManager manager = model.getNDManager().newSubManager()) {
                NDArray lhs = manager.create(new float[] {1f, 2f, 3f, 4f}, new Shape(4));
                NDArray rhs = manager.create(new float[] {10f, 20f, 30f, 40f}, new Shape(4));

                NDList outputs = model.getBlock().forward(null, new NDList(lhs, rhs), false);

                assertEquals(1, outputs.size());
                assertArrayEquals(new long[] {4L}, outputs.get(0).getShape().getShape());
                assertArrayEquals(
                        new float[] {11f, 22f, 33f, 44f},
                        outputs.get(0).toFloatArray(),
                        1e-6f);
            }
        }
    }

    @Test
    void runsAddWithLocalTaskDriver() throws Exception {
        Path modelDir = Paths.get("src/test/resources/models");

        try (Model model = Model.newInstance("add", "IREE")) {
            model.load(modelDir, "add", Map.of("entryPoint", "module.add", "device", "local-task"));

            try (NDManager manager = model.getNDManager().newSubManager()) {
                NDArray lhs = manager.create(new float[] {1f, 2f, 3f, 4f}, new Shape(4));
                NDArray rhs = manager.create(new float[] {10f, 20f, 30f, 40f}, new Shape(4));

                NDList outputs = model.getBlock().forward(null, new NDList(lhs, rhs), false);

                assertEquals(1, outputs.size());
                assertArrayEquals(
                        new float[] {11f, 22f, 33f, 44f},
                        outputs.get(0).toFloatArray(),
                        1e-6f);
            }
        }
    }

    /**
     * The end-to-end proof that {@code iree.engine.alignedBuffers=true} changes
     * per-call behavior through the full DJL stack: engine-allocated aligned
     * input buffers make every input import zero-copy (outcomes {1,1}), with
     * the golden result unchanged. The flag is read per allocation, so setting
     * it here (and clearing it in finally) is sufficient.
     */
    @Test
    void runsAddWithAlignedBuffersFlag() throws Exception {
        System.setProperty("iree.engine.alignedBuffers", "true");
        try {
            Path modelDir = Paths.get("src/test/resources/models");
            try (Model model = Model.newInstance("add", "IREE")) {
                model.load(modelDir, "add", Map.of("entryPoint", "module.add"));
                try (NDManager manager = model.getNDManager().newSubManager()) {
                    NDArray lhs = manager.create(new float[] {1f, 2f, 3f, 4f}, new Shape(4));
                    NDArray rhs = manager.create(new float[] {10f, 20f, 30f, 40f}, new Shape(4));

                    NDList outputs = model.getBlock().forward(null, new NDList(lhs, rhs), false);

                    assertEquals(1, outputs.size());
                    assertArrayEquals(
                            new float[] {11f, 22f, 33f, 44f},
                            outputs.get(0).toFloatArray(),
                            1e-6f);
                    assertArrayEquals(
                            new int[] {1, 1},
                            ((IreeSymbolBlock) model.getBlock()).getLastImportOutcomes());
                }
            }
        } finally {
            System.clearProperty("iree.engine.alignedBuffers");
        }
    }

    @Test
    void runsAddWithMmapLoadMode() throws Exception {
        Path modelDir = Paths.get("src/test/resources/models");

        try (Model model = Model.newInstance("add", "IREE")) {
            model.load(
                    modelDir,
                    "add",
                    Map.of("entryPoint", "module.add", "vmfbLoadMode", "mmap"));

            try (NDManager manager = model.getNDManager().newSubManager()) {
                NDArray lhs = manager.create(new float[] {1f, 2f, 3f, 4f}, new Shape(4));
                NDArray rhs = manager.create(new float[] {10f, 20f, 30f, 40f}, new Shape(4));

                NDList outputs = model.getBlock().forward(null, new NDList(lhs, rhs), false);

                assertEquals(1, outputs.size());
                assertArrayEquals(
                        new float[] {11f, 22f, 33f, 44f},
                        outputs.get(0).toFloatArray(),
                        1e-6f);
            }
        }
    }

    @Test
    void rejectsUnknownVmfbLoadMode() {
        Path modelDir = Paths.get("src/test/resources/models");

        try (Model model = Model.newInstance("add", "IREE")) {
            assertThrows(
                    IllegalArgumentException.class,
                    () ->
                            model.load(
                                    modelDir,
                                    "add",
                                    Map.of(
                                            "entryPoint",
                                            "module.add",
                                            "vmfbLoadMode",
                                            "invalid")));
        }
    }

    @Test
    void forwardHandlesNonIreeDirectAndRejectsNonDirectInputs() throws Exception {
        Path modelDir = Paths.get("src/test/resources/models");
        try (Model model = Model.newInstance("add", "IREE")) {
            model.load(modelDir, "add", Map.of("entryPoint", "module.add"));
            try (NDManager manager = model.getNDManager().newSubManager()) {
                ByteBuffer directLhs =
                        ByteBuffer.allocateDirect(4 * Float.BYTES).order(ByteOrder.nativeOrder());
                directLhs.asFloatBuffer().put(new float[] {1f, 2f, 3f, 4f});
                NDArray foreignDirect = new ForeignBufferNDArray(manager, directLhs, new Shape(4));
                NDArray rhs = manager.create(new float[] {10f, 20f, 30f, 40f}, new Shape(4));

                NDList outputs =
                        model.getBlock().forward(null, new NDList(foreignDirect, rhs), false);
                assertArrayEquals(
                        new float[] {11f, 22f, 33f, 44f}, outputs.get(0).toFloatArray(), 1e-6f);

                NDArray foreignHeap =
                        new ForeignBufferNDArray(manager, ByteBuffer.allocate(16), new Shape(4));
                assertThrows(
                        IllegalArgumentException.class,
                        () ->
                                model.getBlock()
                                        .forward(null, new NDList(foreignHeap, rhs), false));
            }
        }
    }

    private static final class ForeignBufferNDArray extends NDArrayAdapter {
        private final ByteBuffer buffer;

        ForeignBufferNDArray(NDManager manager, ByteBuffer buffer, Shape shape) {
            super(manager, manager, shape, DataType.FLOAT32, NDManager.nextUid());
            this.buffer = buffer;
        }

        @Override
        public void intern(NDArray replaced) {}

        @Override
        public void detach() {}

        @Override
        public ByteBuffer toByteBuffer(boolean tryDirect) {
            return buffer.duplicate();
        }

        @Override
        public SparseFormat getSparseFormat() {
            return SparseFormat.DENSE;
        }
    }
}
