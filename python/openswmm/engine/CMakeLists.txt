# ============================================================================
# openswmm.engine — Cython bindings for the OpenSWMM 6.x C API.
#
# Every extension is built through add_cython_extension() (see
# python/cmake/CythonHelpers.cmake) so directives, RPATH, visibility,
# symbol export, and install rules stay uniform across modules.
#
# CMake target names carry an "engine_" prefix to avoid collisions with the
# identically-named legacy modules (legacy/engine/_solver.pyx, etc.).  The
# helper sets OUTPUT_NAME so the on-disk filename remains the bare module
# name and Python imports resolve correctly.
# ============================================================================

set(_engine_modules
    _datetime
    _solver
    _model
    _edit
    _nodes
    _links
    _xsect
    _subcatchments
    _gages
    _hotstart
    _massbalance
    _pollutants
    _tables
    _inflows
    _controls
    _infrastructure
    _quality
    _initial_quality
    _reactions
    _heat
    _water_age
    _transport
    _process_components
    _statistics
    _output_reader
    _output2d
    _trace
    _particle_tracking
    _spatial
    _forcing
    _climate
    _snow
    _checkpoint
    _split
    _passive_exchange
)

if(OPENSWMM_ENGINE_ABI_MANIFEST)
    install(FILES "${OPENSWMM_ENGINE_ABI_MANIFEST}"
        DESTINATION openswmm/engine RENAME _abi.json)
endif()

foreach(_mod IN LISTS _engine_modules)
    add_cython_extension(
        NAME        ${_mod}
        TARGET      engine_${_mod}
        SOURCE      ${_mod}.pyx
        INSTALL_DIR openswmm/engine
        LIBS        openswmm::engine
    )
endforeach()

# Optional 2-D module (off by default).
if(OPENSWMM_BUILD_2D)
    add_cython_extension(NAME _snow2d TARGET engine__snow2d SOURCE _snow2d.pyx
        INSTALL_DIR openswmm/engine LIBS openswmm::engine)
    add_cython_extension(NAME _coupling TARGET engine__coupling SOURCE _coupling.pyx
        INSTALL_DIR openswmm/engine LIBS openswmm::engine)
    add_cython_extension(NAME _surface_quality TARGET engine__surface_quality SOURCE _surface_quality.pyx
        INSTALL_DIR openswmm/engine LIBS openswmm::engine)
    add_cython_extension(NAME _gw_transport TARGET engine__gw_transport SOURCE _gw_transport.pyx
        INSTALL_DIR openswmm/engine LIBS openswmm::engine)
    add_cython_extension(
        NAME _groundwater TARGET engine__groundwater SOURCE _groundwater.pyx
        INSTALL_DIR openswmm/engine LIBS openswmm::engine)
    add_cython_extension(
        NAME        _2d
        TARGET      engine__2d
        SOURCE      _2d.pyx
        INSTALL_DIR openswmm/engine
        LIBS        openswmm::engine
    )
endif()

# GeoPackage support is optional — built only when the engine target was
# configured with OPENSWMM_WITH_GEOPACKAGE.  When omitted, openswmm.engine
# imports HAS_GEOPACKAGE = False at runtime (see __init__.py).
if(OPENSWMM_WITH_GEOPACKAGE)
    add_cython_extension(
        NAME        _geopackage
        TARGET      engine__geopackage
        SOURCE      _geopackage.pyx
        INSTALL_DIR openswmm/engine
        LIBS        openswmm::engine
    )
endif()
