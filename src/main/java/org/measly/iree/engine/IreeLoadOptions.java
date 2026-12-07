package org.measly.iree.engine;

import java.util.Map;

/**
 * The {@code Model.load} options that this engine consumes, with defaults. The single home of
 * option-key names and defaults.
 *
 * <p>Each option has its own precedence against {@link ModelManifest}: {@code entryPoint} falls
 * back to the manifest and then to {@code module.main}; {@code device}, {@code allowUnsafePaths},
 * and {@code vmfbLoadMode} are option-only and are never read from a manifest — in particular, a
 * manifest can never set {@code allowUnsafePaths} to authorize its own path escapes.
 *
 * @param entryPoint entry-point override, applied on top of the manifest
 *     value; null means "let the manifest (or the {@code module.main}
 *     default) decide"
 * @param device the IREE HAL driver; option-only, never read from a manifest
 * @param allowUnsafePaths permit assets that resolve outside the manifest
 *     directory; option-only, never read from a manifest
 * @param vmfbLoadMode how {@code .vmfb} files are loaded from disk: {@code "file"} (default,
 *     single native read into memory) or {@code "mmap"} (read-only memory map; faster load and
 *     shared constant pages across instances, but callers must not truncate/overwrite the file in
 *     place while loaded). Falls back to system property {@code iree.engine.vmfbLoadMode}.
 */
public record IreeLoadOptions(
        String entryPoint, String device, boolean allowUnsafePaths, String vmfbLoadMode) {

    private static final String KEY_ENTRY_POINT = "entryPoint";
    private static final String KEY_DEVICE = "device";
    private static final String KEY_ALLOW_UNSAFE_PATHS = "allowUnsafePaths";
    private static final String KEY_VMFB_LOAD_MODE = "vmfbLoadMode";
    private static final String PROP_VMFB_LOAD_MODE = "iree.engine.vmfbLoadMode";
    private static final String DEFAULT_DEVICE = "local-sync";
    /** Read {@code .vmfb} bytes once into native memory (default). */
    public static final String VMFB_LOAD_MODE_FILE = "file";
    /** Memory-map the {@code .vmfb} file read-only. */
    public static final String VMFB_LOAD_MODE_MMAP = "mmap";

    /**
     * Convenience constructor defaulting {@code vmfbLoadMode} to {@link #VMFB_LOAD_MODE_FILE}.
     *
     * @param entryPoint entry-point override, or {@code null}
     * @param device the IREE HAL driver
     * @param allowUnsafePaths permit assets outside the manifest directory
     */
    public IreeLoadOptions(String entryPoint, String device, boolean allowUnsafePaths) {
        this(entryPoint, device, allowUnsafePaths, VMFB_LOAD_MODE_FILE);
    }

    /**
     * Returns {@code true} when {@link #vmfbLoadMode()} selects memory-mapped loading.
     *
     * @return {@code true} for {@code "mmap"}, {@code false} for {@code "file"}
     */
    public boolean useMmap() {
        return VMFB_LOAD_MODE_MMAP.equals(vmfbLoadMode);
    }

    /**
     * Reads options from the raw {@code Map<String, ?>} that {@code Model.load} receives.
     *
     * <p>Every value is read leniently: {@code entryPoint} and {@code device} are converted with
     * {@code String.valueOf}, and {@code allowUnsafePaths} with {@code Boolean.parseBoolean}
     * (so anything but a case-insensitive {@code "true"} yields {@code false}, including a
     * missing key). {@code vmfbLoadMode} accepts {@code "file"} or {@code "mmap"} (falling back to
     * system property {@code iree.engine.vmfbLoadMode}, then {@code "file"}) and rejects unknown
     * values with {@link IllegalArgumentException}. A {@code null} map is treated as no options at
     * all.
     *
     * @param options the raw load options, or {@code null}
     * @return the parsed options, defaults applied for anything absent; never {@code null}
     * @throws IllegalArgumentException if {@code vmfbLoadMode} is neither {@code "file"} nor
     *     {@code "mmap"}
     */
    public static IreeLoadOptions from(Map<String, ?> options) {
        String defaultLoadMode = System.getProperty(PROP_VMFB_LOAD_MODE, VMFB_LOAD_MODE_FILE);
        if (options == null) {
            return new IreeLoadOptions(
                    null, DEFAULT_DEVICE, false, validateLoadMode(defaultLoadMode));
        }
        Object entryPointValue = options.get(KEY_ENTRY_POINT);
        Object deviceValue = options.get(KEY_DEVICE);
        Object loadModeValue = options.get(KEY_VMFB_LOAD_MODE);
        String entryPoint = entryPointValue != null ? String.valueOf(entryPointValue) : null;
        String device = deviceValue != null ? String.valueOf(deviceValue) : DEFAULT_DEVICE;
        boolean allowUnsafePaths =
                Boolean.parseBoolean(String.valueOf(options.get(KEY_ALLOW_UNSAFE_PATHS)));
        String vmfbLoadMode =
                validateLoadMode(
                        loadModeValue != null ? String.valueOf(loadModeValue) : defaultLoadMode);
        return new IreeLoadOptions(entryPoint, device, allowUnsafePaths, vmfbLoadMode);
    }

    private static String validateLoadMode(String mode) {
        if (VMFB_LOAD_MODE_FILE.equals(mode) || VMFB_LOAD_MODE_MMAP.equals(mode)) {
            return mode;
        }
        throw new IllegalArgumentException(
                "Unsupported vmfbLoadMode '"
                        + mode
                        + "'; expected '"
                        + VMFB_LOAD_MODE_FILE
                        + "' or '"
                        + VMFB_LOAD_MODE_MMAP
                        + "'");
    }
}
