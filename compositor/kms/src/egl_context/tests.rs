use super::*;

#[test]
fn production_contexts_request_hardware_gles_without_msaa_or_vsync() {
    let attributes = attributes(PREFERRED_GLES_VERSION);
    let requirements = pixel_format_requirements();

    assert_eq!(attributes.version, (3, 2));
    assert!(!attributes.debug);
    assert!(!attributes.vsync);
    assert_eq!(requirements.hardware_accelerated, Some(true));
    assert_eq!(requirements.multisampling, Some(0));
}

#[test]
fn context_fallback_ends_at_gles_2_0() {
    assert_eq!(
        GLES_CONTEXT_VERSIONS.map(|(version, _)| version),
        [(3, 2), (3, 0), (2, 0)]
    );
    let attributes = attributes(LEGACY_GLES_VERSION);
    assert_eq!(attributes.version, (2, 0));
}
