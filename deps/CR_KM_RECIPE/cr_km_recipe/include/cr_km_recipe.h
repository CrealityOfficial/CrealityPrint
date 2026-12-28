/*
 * cr_km_recipe.h - single public C ABI for the closed-source K-M recipe
 * library.
 *
 * This header is the only file a consumer needs to include. It consolidates
 * the previous three headers (c3dkm.h / c3d_color_recipe.h /
 * cr_close_library.h) into one place. Five layers of API are exposed, in
 * order of increasing abstraction:
 *
 *   1. Low-level K-M math + color-space conversion  (c3dkm_*)
 *   2. Mid-level recipe evaluation                   (c3d_recipe_*)
 *   3. Caller-friendly structured-result wrappers   (cr_close_*)
 *   4. Stateless model matching + recipe prediction (cr_close_match_palette,
 *                                                   cr_close_evaluate_recipes)
 *   5. Shared resource catalog + matching by material IDs
 *
 * The high-level layer (3) is what C3DSlicer's ColorDecomposeRecipe.cpp uses.
 * Layers (1) and (2) are kept for diagnostics, scripting tools and the
 * library's own internal tests.
 *
 * All functions return 0 on success and non-zero on error. All output buffers
 * are caller-allocated.
 */
#ifndef CR_KM_RECIPE_H
#define CR_KM_RECIPE_H

#include <cstdint>
#include <cstddef>

/* ---------------------------------------------------------------------------
 * Export-macro selection.
 *
 *   CR_CLOSE_STATIC_DEFINE   defined  -> CR_CLOSE_API is empty (the consumer
 *                                       links against the static archive,
 *                                       symbols come from .obj files).
 *   CR_CLOSE_LIBRARY_EXPORTS defined  -> CR_CLOSE_API is __declspec(dllexport)
 *                                       (the library is being built).
 *   otherwise                           -> __declspec(dllimport) on Windows,
 *                                       __attribute__((visibility("default")))
 *                                       on Linux/macOS.
 * ------------------------------------------------------------------------- */
#ifdef CR_CLOSE_STATIC_DEFINE
    #define CR_CLOSE_API
#elif defined(_WIN32)
    #ifdef CR_CLOSE_LIBRARY_EXPORTS
        #define CR_CLOSE_API __declspec(dllexport)
    #else
        #define CR_CLOSE_API __declspec(dllimport)
    #endif
#else
    #define CR_CLOSE_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * Layer 1 - K-M math + color-space conversion.
 *
 * Spectra are 43 doubles on a 360..780nm grid, 10nm interval. The CIE grid
 * is 41 points (380..780nm); the engine performs the linear interpolation
 * internally.
 * ======================================================================== */

#define C3DKM_SPECTRUM_POINTS 43
#define C3DKM_CIE_POINTS      41

/* Basic color types (passed across the ABI as plain structs of doubles). */
typedef struct {
    double v[C3DKM_SPECTRUM_POINTS];
} C3dkmSpectrum;

typedef struct {
    double x, y, z;
} C3dkmXyz;

typedef struct {
    double L, a, b;
} C3dkmLab;

typedef struct {
    unsigned char r, g, b;
} C3dkmSrgb;

/* --- Core K-M math ----------------------------------------------------- */

CR_CLOSE_API double c3dkm_function(double r_fraction);
CR_CLOSE_API double c3dkm_inverse(double ks);

/* out_spectrum must point to C3DKM_SPECTRUM_POINTS doubles. */
CR_CLOSE_API int c3dkm_mix_spectra(const C3dkmSpectrum* spectra,
                                   const int* weights,
                                   unsigned int count,
                                   double* out_spectrum);

/* --- Color space conversion ------------------------------------------- */

CR_CLOSE_API C3dkmXyz c3dkm_reflectance_to_xyz(const double* spectrum);
CR_CLOSE_API C3dkmLab c3dkm_xyz_to_lab(C3dkmXyz xyz);
CR_CLOSE_API C3dkmSrgb c3dkm_lab_to_srgb(C3dkmLab lab);
CR_CLOSE_API C3dkmLab c3dkm_srgb_to_lab(C3dkmSrgb rgb);
/* Independent CIE76 utility retained with its original Euclidean meaning. */
CR_CLOSE_API double   c3dkm_delta_e76(C3dkmLab a, C3dkmLab b);
/* CIEDE2000, with standard parametric factors kL = kC = kH = 1. */
CR_CLOSE_API double   c3dkm_delta_e2000(C3dkmLab a, C3dkmLab b);

/* --- Convenience ------------------------------------------------------ */

/* out_hex must point to at least 8 bytes. Returns 0 on success. */
CR_CLOSE_API int c3dkm_rgb_to_hex(C3dkmSrgb rgb, char* out_hex);

/* Returns 1 on success and fills out_rgb. 0 on parse failure. */
CR_CLOSE_API int c3dkm_hex_to_rgb(const char* hex, C3dkmSrgb* out_rgb);

/* ===========================================================================
 * Layer 2 - Mid-level recipe evaluation.
 *
 * Uses caller-allocated buffers; the host translates its own std::string /
 * std::vector types when invoking these entry points.
 * ======================================================================== */

/* Mode codes shared with the higher level dialogs. Keep in sync with the
 * C++ ColorDecomposeRecipeMode enum in the host project. */
#define C3D_RECIPE_MODE_MATERIAL_LIST 0
#define C3D_RECIPE_MODE_CMYW          1
#define C3D_RECIPE_MODE_RYBW          2

struct C3dRecipeComponent {
    int          ratio;          /* integer 0..100                            */
    unsigned int filament_index; /* 1-based physical; 0 for standard base     */
    char         color_hex[8];   /* "#RRGGBB\0"                                */
    char         base_color[16]; /* "Cyan", "Magenta", ... or empty            */
    int          has_spectrum;   /* 0 / 1                                      */
    double       spectrum[C3DKM_SPECTRUM_POINTS];
};

struct C3dRecipeResult {
    int  valid;             /* 0 / 1                                  */
    int  mode;              /* C3D_RECIPE_MODE_*                      */
    char matched_color_hex[8];
    unsigned int component_count;
    /* Caller-allocated; sized by the recipe's worst case (4 components). */
    C3dRecipeComponent* components;
    unsigned int        components_capacity;
};

/* Host populates a C3dRecipeResult with `components` pointing to caller
 * memory of at least `capacity` entries. The engine writes at most 4 entries
 * and updates `component_count`. Returns 0 on success.
 *
 * target_rgb in 0..255. The physical-filament entry point uses RGB-only
 * symmetric quadratic mixing (strength 0.35), with 1/2/3-color recipes.
 * preferred_material_type is reserved; the caller filters compatible materials.
 * No spectrum is inferred from RGB. Standard CMYW/RYBW recipes use measured spectra.
 */
CR_CLOSE_API int c3d_recipe_recommend_from_physical_filaments(
    C3dkmSrgb target_rgb,
    const C3dkmSrgb* filament_colors,
    const unsigned int* filament_indices,
    unsigned int filament_count,
    const char* preferred_material_type,
    C3dRecipeResult* out_result);

CR_CLOSE_API int c3d_recipe_lookup_standard_recipe(
    C3dkmSrgb target_rgb,
    int mode,
    const char* preferred_material_type,
    C3dRecipeResult* out_result);

CR_CLOSE_API int c3d_recipe_has_base_color_spectrum(
    int mode, const char* material, const char* base_color);

/* Set the resources directory used by the recipe engine (overrides the
 * CR_CLOSE_RESOURCES_DIR environment variable). Pass NULL / empty to clear.
 * The path is copied internally. Thread-safe.
 */
CR_CLOSE_API void c3d_recipe_set_resources_dir(const char* path);

/* ===========================================================================
 * Layer 3 - Caller-friendly structured-result wrappers.
 *
 * These are what C3DSlicer's ColorDecomposeRecipe.cpp calls. They are thin
 * adapters over Layer 2: they take std::vector / std::string analogues
 * spelled out as flat C arrays, then call into the engine and translate
 * the result into a single CRCloseRecipeResult that the caller must free
 * via free_close_recipe_result().
 * ======================================================================== */

/* One raw physical filament entry. hex / name / type are NUL-terminated C
 * strings. This legacy physical-filament wrapper consumes color_hex and
 * filament_index only. The other fields, including spectrum, are retained
 * for ABI compatibility and do not select a spectral prediction path.
 * Material compatibility is checked by the caller. No spectrum is synthesized.
 */
struct CRCloseFilament {
    const char* color_hex;       /* "#RRGGBB"                       */
    const char* name;
    const char* type;
    unsigned int filament_index; /* 1-based                         */
    int has_spectrum;            /* 0 / 1                           */
    const double* spectrum;      /* 43 doubles or NULL              */
};

struct CRCloseComponent {
    const char* color_hex;       /* "#RRGGBB" of the recommended     */
    const char* base_color;      /* "Cyan" / "Magenta" / ... or ""   */
    int          ratio;          /* integer 0..100                   */
    unsigned int filament_index; /* 1-based; 0 for standard base     */
    int          has_spectrum;   /* 0 / 1                           */
    const double* spectrum;      /* 43 doubles or NULL              */
};

struct CRCloseRecipeResult {
    int           valid;             /* 0 / 1                       */
    int           mode;              /* 0=MaterialList,1=CMYW,2=RYBW */
    const char*   matched_color_hex; /* "#RRGGBB" or NULL           */
    unsigned int  component_count;
    const CRCloseComponent* components;
};

/* Returns 0 on success, non-zero on error. */
CR_CLOSE_API int cr_close_recommend_from_physical_filaments(
    unsigned char target_r, unsigned char target_g, unsigned char target_b,
    const CRCloseFilament* filaments, unsigned int filament_count,
    const char* preferred_material_type,
    CRCloseRecipeResult* out_result);

CR_CLOSE_API int cr_close_lookup_standard_recipe(
    unsigned char target_r, unsigned char target_g, unsigned char target_b,
    int mode, /* 0=MaterialList, 1=CMYW, 2=RYBW */
    const char* preferred_material_type,
    CRCloseRecipeResult* out_result);

/* 1=CMYW, 2=RYBW. */
CR_CLOSE_API int cr_close_has_base_color_spectrum(
    int mode, const char* material, const char* base_color);

/* Return the HEX for the requested mode, material and base color from
 * base_color_spectra.json. Measured entries always use the existing engine's
 * D65/CIE 1931 2-degree spectrum-derived sRGB. HEX is the current JSON field;
 * official_hex is accepted only as a legacy input alias. The historical C
 * function name is retained for ABI compatibility. Returned strings remain
 * valid for the lifetime of the library, including resource refreshes.
 * Empty or generic PLA material defaults to Hyper PLA. Missing data uses the legacy mode
 * fallback table. Call cr_close_set_resources_dir after replacing the file,
 * including when the resource directory path has not changed. */
CR_CLOSE_API const char* cr_close_get_base_official_hex(
    int mode, const char* material, const char* base_color);

/* Legacy symbol name retained for ABI compatibility. HEX-only inputs use
 * symmetric quadratic RGB mixing (strength 0.35), never synthetic spectra.
 * Weights must be nonnegative with a positive sum; result needs >=8 bytes.
 * Returns nonzero for invalid input. For measured spectra use c3dkm_mix_spectra.
 */
CR_CLOSE_API int cr_close_km_blend_color_multi_hex(
    const char* const* hex_colors, const int* weights, unsigned int count,
    char* out_hex);

/* Optional override of the resources directory. Pass NULL to clear.
 * The path is copied internally. Thread-safe. */
CR_CLOSE_API void cr_close_set_resources_dir(const char* path);

/* ===========================================================================
 * Layer 4 - Stateless model-color matching and recipe prediction.
 *
 * The caller supplies compatible materials; this layer has no material-family,
 * 3MF, UI, filesystem or global-catalog dependency. Calls may run concurrently
 * with independent output buffers. All input arrays are borrowed only during
 * the call. All output memory belongs to the caller; nothing needs freeing.
 * RGB is 8-bit sRGB. Spectra contain 43 finite reflectance percentages [0,100].
 * ======================================================================== */

#define CR_MATCH_MAX_MATERIALS 16
#define CR_MATCH_MAX_PALETTE 4
#define CR_MATCH_MAX_COMPONENTS 3
#define CR_MATCH_MAX_TARGETS 4096
#define CR_MATCH_MAX_RECIPES 4096

#define CR_MATCH_OK 0
#define CR_MATCH_INVALID_ARGUMENT 1
#define CR_MATCH_BUFFER_TOO_SMALL 2
#define CR_MATCH_LIMIT_EXCEEDED 3
#define CR_MATCH_DUPLICATE_ID 4
#define CR_MATCH_UNKNOWN_MATERIAL 5
#define CR_MATCH_INVALID_SPECTRUM 6
#define CR_MATCH_OUT_OF_MEMORY 7
#define CR_MATCH_INTERNAL_ERROR 8
#define CR_MATCH_IO_ERROR 9
#define CR_MATCH_INVALID_JSON 10
#define CR_MATCH_CATALOG_CONFLICT 11
#define CR_MATCH_LIBRARY_MISMATCH 12
#define CR_MATCH_UNKNOWN_LIBRARY 13

#define CR_MATCH_MODE_SMART 0
#define CR_MATCH_MODE_FIXED 1
#define CR_MATCH_MODEL_POLYNOMIAL 0
#define CR_MATCH_MODEL_SPECTRUM 1

struct CRMatchMaterial {
    uint64_t id;                  /* unique, caller-defined; zero is permitted */
    C3dkmSrgb rgb;                /* own color: pure output and one of the matching references */
    int has_spectrum;             /* exactly 0 or 1 */
    const double* spectrum;      /* 43 values when has_spectrum == 1 */
    int has_polynomial_strength;  /* 0: default 0.35; 1: explicit value below */
    double polynomial_strength;  /* finite, nonnegative; 0 means linear mixing */
};

struct CRMatchTarget {
    uint64_t id;                  /* unique within this request */
    C3dkmSrgb rgb;
    double weight;               /* finite and >0; need not sum to 1 or 100 */
};

struct CRMatchComponent {
    uint64_t material_id;
    int weight;                  /* recommendation: percent, summing to 100 */
};

struct CRMatchRequest {
    size_t struct_size;          /* initialize to sizeof(CRMatchRequest) */
    const CRMatchMaterial* materials;
    unsigned int material_count;
    const CRMatchTarget* targets;
    unsigned int target_count;
    int mode;                    /* CR_MATCH_MODE_* */
    unsigned int max_materials;  /* SMART: 1..4; FIXED: ignored */
    const uint64_t* fixed_material_ids; /* FIXED: allowed palette, 1..4 IDs */
    unsigned int fixed_material_count; /* SMART: must be zero */
};

/* Matching and prediction errors use CIEDE2000. Legacy *_e76 names below
 * alias the SAME storage for source/ABI compatibility; they do not provide
 * a separate CIE76 result. Request signatures and result layouts are unchanged.
 */
struct CRMatchColorResult {
    uint64_t target_id;
    double normalized_weight;   /* normalized input weight, before scoring quantization */
    C3dkmSrgb predicted_rgb;
    union {
        double delta_e2000;
        double delta_e76;         /* legacy alias; value is CIEDE2000 */
    };
    int mix_model;               /* CR_MATCH_MODEL_* */
    unsigned int component_count;
    CRMatchComponent components[CR_MATCH_MAX_COMPONENTS];
};

struct CRMatchResult {
    CRMatchColorResult* colors;  /* caller-owned array */
    unsigned int colors_capacity;
    unsigned int color_count;   /* required count on BUFFER_TOO_SMALL */
    uint64_t selected_material_ids[CR_MATCH_MAX_PALETTE];
    unsigned int selected_material_count;
    union {
        double weighted_mean_delta_e2000;
        double weighted_mean_delta_e76; /* legacy alias; value is CIEDE2000 */
    };
    union {
        double max_delta_e2000;
        double max_delta_e76;     /* legacy alias; value is CIEDE2000 */
    };
};

/* Searches pure colors and 2/3-color recipes on a 5% grid (minimum 10%).
 * SMART chooses at most max_materials; FIXED keeps the entire supplied palette.
 * Equal target RGBs share relative-area tiers 1/1.5/2. SMART raises skin-like
 * colors to tier 2; ordinary Hyper PLA catalog requests retain the bounded
 * Apricot/Peach Fuzz preference. This is color similarity, not semantic detection.
 * After standard CIEDE2000 fitting, pale chromatic targets may spend up to +2
 * Delta E to reduce a/b error without worsening non-pale targets. Catalog-identified
 * Hyper PLA Translucent may spend up to +4 Delta E to avoid high-chroma targets
 * becoming gray, subject to hue/lightness limits. Other rows retain their recipes.
 * Both budgets also apply against the candidate palette's distance minimum.
 * Prediction and reported delta_e2000 remain standard CIEDE2000; result means
 * use original area weights, not selection scores. Pure candidates choose the
 * closer own-RGB or direct spectrum Lab reference for selection and budgets
 * (ties within 1e-12 retain own RGB), but output own RGB and its error. Mixed
 * candidates retain measured/spectral/polynomial prediction. Manual
 * evaluation never reranks. ABI layouts and signatures are unchanged.
 * Material/target order is preserved. Ties are deterministic in input order.
 * No output array entries are written on failure. BUFFER_TOO_SMALL only updates
 * result metadata, including the required color_count.
 */
CR_CLOSE_API int cr_close_match_palette(const CRMatchRequest* request,
                                       CRMatchResult* result);

/* Shared pure-color selection score for host candidate enumeration. A null
 * spectrum uses own_color only; otherwise provide 43 finite reflectance values
 * in [0,100]. Returns CR_MATCH_INVALID_ARGUMENT without writing out_error on
 * invalid input. This is a ranking score, not the displayed-color error.
 */
CR_CLOSE_API int cr_close_pure_color_match_error(C3dkmSrgb target,
    C3dkmSrgb own_color, const double* spectrum, double* out_error);

struct CRMatchRecipe {
    uint64_t id;                  /* unique within this request */
    unsigned int component_count; /* 1..3, unique material IDs */
    CRMatchComponent components[CR_MATCH_MAX_COMPONENTS];
    int has_target;               /* exactly 0 or 1; enables delta_e2000 */
    C3dkmSrgb target_rgb;
};

struct CRPredictRequest {
    size_t struct_size;          /* initialize to sizeof(CRPredictRequest) */
    const CRMatchMaterial* materials;
    unsigned int material_count;
    const CRMatchRecipe* recipes;
    unsigned int recipe_count;
};

struct CRRecipePrediction {
    uint64_t recipe_id;
    int status;                  /* CR_MATCH_OK or a per-recipe error */
    C3dkmSrgb predicted_rgb;
    union {
        double delta_e2000;       /* zero when has_target == 0 */
        double delta_e76;         /* legacy alias; value is CIEDE2000 */
    };
    int mix_model;
};

struct CRPredictResult {
    CRRecipePrediction* predictions; /* caller-owned array */
    unsigned int predictions_capacity;
    unsigned int prediction_count;  /* required count on BUFFER_TOO_SMALL */
};

/* Evaluates existing recipes without searching. Weights must be nonnegative
 * with a positive total; zero-weight entries do not affect model selection.
 * If every contributing material has a spectrum, use K-M and score its raw
 * Lab (before sRGB gamut clipping). Otherwise use the RGB quadratic model,
 * with the weighted mean polynomial strength. A spectral material's RGB for
 * this fallback is derived from its spectrum, not its supplied rgb field.
 * Invalid recipes receive independent status values; other recipes continue.
 * A zero function return means the batch was evaluated, not that every recipe
 * succeeded. Invalid request/catalog or insufficient capacity writes no array
 * entries. No material-family checks are performed. Unlike matching, these
 * physical prediction APIs retain spectrum-derived colors for pure recipes.
 */
CR_CLOSE_API int cr_close_evaluate_recipes(const CRPredictRequest* request,
                                          CRPredictResult* result);

/* ===========================================================================
 * Layer 5 - Shared JSON catalog, loaded and owned by the closed library.
 *
 * Uses the same base_color_spectra.json as the legacy standard recipe API.
 * The host selects a library_id for matching/prediction; it need not parse JSON
 * or copy spectra into requests. Optional ID subsets support host filtering.
 * Catalog matching and prediction load the adjacent measured recipe resource
 * into the snapshot and score eligible mixed recipes with measured Lab before
 * spectral K-M. Pure matching uses the closer official SKU color (catalog RGB
 * fallback) or direct spectrum Lab, while always returning the official/own RGB
 * and its error. Physical evaluate APIs retain measured spectra for pure
 * recipes. Absent measured recipes retain spectral/polynomial prediction. Layer 4 does
 * not infer product identities and retains its filesystem-independent behavior.
 * ======================================================================== */

#define CR_CATALOG_MAX_MATERIALS 1024
/* Catalog group bits, separate from CR_MATCH_MODE_* and legacy recipe modes. */
#define CR_CATALOG_STANDARD_CMYW 1
#define CR_CATALOG_STANDARD_RYBW 2
#define CR_CATALOG_STANDARD_CMYK 4
#define CR_CATALOG_STANDARD_RYBK 8

struct CRMaterialCatalog; /* immutable snapshot; opaque to callers */

struct CRCatalogMaterialInfo {
    uint64_t id;                  /* use this ID in match/recipe components */
    const char* source_id;        /* canonical SKU, or legacy fallback; never null */
    const char* sku;              /* supplier identity; may be empty for legacy input */
    const char* material;         /* e.g. Hyper PLA; host handles compatibility */
    const char* color_name;
    const char* material_family;  /* optional metadata, empty if absent */
    const char* official_hex;     /* spectrum-derived HEX when measured; legacy ABI member name */
    C3dkmSrgb rgb;                /* spectrum-derived when has_spectrum == 1 */
    int has_spectrum;
    double polynomial_strength;  /* effective value, default 0.35 */
    unsigned int standard_modes; /* bitwise OR of CR_CATALOG_STANDARD_* */
};

/* Loads a fresh immutable snapshot. json_path is a UTF-8 file path; NULL uses
 * <resources>/filament_mixing/base_color_spectra.json, with resources selected
 * by cr_close_set_resources_dir (or CR_CLOSE_RESOURCES_DIR when unset).
 * Supports legacy entries plus optional additional_materials in the SAME file.
 * Either array may add group membership through standard_modes string arrays
 * (CMYW, RYBW, CMYK, RYBK), combined with the entries mode instead of replacing it.
 * Records carry library_id; known legacy Hyper PLA/reference IDs are migrated
 * when it is absent. Unknown custom materials must specify their library.
 * Both arrays use nonempty sku as their identity; no JSON id is required.
 * SKU takes precedence over legacy id/filament_id regardless of key order.
 * Only old input without a nonempty SKU uses historical identity fallbacks.
 * Returned source_id is the canonical SKU for new data. Numeric IDs derive from
 * that identity, so reload/re-enumerate after changing a SKU; do not hard-code IDs.
 * Repeated roles with one identity become one material; conflicting
 * data/ID collisions fail explicitly. Decimal source IDs fitting uint64_t are
 * preserved; other source IDs use stable FNV-1a 64-bit IDs. Read IDs via query.
 * No data is published on failure; *out_catalog is unchanged. File limit: 4 MiB.
 * After a file/path change, load a new snapshot and free the old one after its
 * users finish. Existing snapshots and their results do not change implicitly.
 */
CR_CLOSE_API int cr_close_open_material_catalog(const char* json_path,
                                               CRMaterialCatalog** out_catalog);
CR_CLOSE_API void cr_close_free_material_catalog(CRMaterialCatalog* catalog);

/* Enumerates unique materials in file order (entries first, additions second).
 * NULL + capacity 0 queries the required count (BUFFER_TOO_SMALL). On failure,
 * no info entries are written. Strings are borrowed until catalog is freed;
 * do not free them. Info arrays remain caller-owned. Concurrent reads/matching
 * are safe; freeing the catalog requires all its calls/readers to have finished.
 */
CR_CLOSE_API int cr_close_get_catalog_materials(const CRMaterialCatalog* catalog,
                                               CRCatalogMaterialInfo* materials,
                                               unsigned int capacity,
                                               unsigned int* count);

/* Material libraries are independent recipe pools, not material families.
 * Hyper PLA and Polymaker can both be PLA but cannot share a recipe/palette.
 * All strings are borrowed from the immutable catalog snapshot.
 */
struct CRCatalogLibraryInfo {
    const char* library_id;
    unsigned int material_count;
};

/* Enumerate libraries in first-material order. Query capacity/ownership rules
 * are identical to cr_close_get_catalog_materials. The all-material query is
 * for inspection. Library queries support material selection/display; matching
 * can use library_id directly without enumerating its materials first.
 */
CR_CLOSE_API int cr_close_get_catalog_libraries(const CRMaterialCatalog* catalog,
                                               CRCatalogLibraryInfo* libraries,
                                               unsigned int capacity,
                                               unsigned int* count);
CR_CLOSE_API int cr_close_get_library_materials(const CRMaterialCatalog* catalog,
                                               const char* library_id,
                                               CRCatalogMaterialInfo* materials,
                                               unsigned int capacity,
                                               unsigned int* count);

/* Preferred operation API: select the material library on EACH call.
 * SMART with material_ids == NULL and material_count == 0 uses every material
 * in that library, in catalog order (at most CR_MATCH_MAX_MATERIALS).
 * To apply host compatibility filters, supply a subset of 1..16 unique IDs.
 * FIXED requires 1..4 unique palette IDs. Explicit IDs set material/tie order.
 * Every supplied ID must belong to library_id, even a single-material palette.
 * A missing library returns UNKNOWN_LIBRARY; an ID in another library returns
 * LIBRARY_MISMATCH; an absent ID returns UNKNOWN_MATERIAL. There is no automatic
 * library fallback or candidate truncation. NULL/empty library_id is invalid.
 * Search, scoring, capacities and output ownership match cr_close_match_palette.
 */
struct CRLibraryMatchRequest {
    size_t struct_size;          /* sizeof(CRLibraryMatchRequest) */
    const CRMaterialCatalog* catalog;
    const char* library_id;      /* required, e.g. "hyper_pla" or "polymaker" */
    const uint64_t* material_ids; /* SMART: optional subset; FIXED: palette */
    unsigned int material_count; /* SMART: 0 for whole library, else 1..16 */
    const CRMatchTarget* targets;
    unsigned int target_count;
    int mode;                    /* CR_MATCH_MODE_* */
    unsigned int max_materials;  /* SMART: 1..4; FIXED: ignored */
};

CR_CLOSE_API int cr_close_match_library_palette(const CRLibraryMatchRequest* request,
                                                CRMatchResult* result);

struct CRLibraryPredictRequest {
    size_t struct_size;          /* sizeof(CRLibraryPredictRequest) */
    const CRMaterialCatalog* catalog;
    const char* library_id;      /* required; use the same library as matching */
    const CRMatchRecipe* recipes;
    unsigned int recipe_count;
};

/* Preview recipes using the selected library; no material working set is needed.
 * Recipe component IDs are resolved ONLY within library_id. An absent or
 * out-of-library ID produces UNKNOWN_MATERIAL for that recipe; other recipes
 * continue. Unknown library is a batch error (UNKNOWN_LIBRARY). Libraries with
 * more than 16 materials are supported for prediction, up to the catalog limit.
 * Other batch/per-recipe errors and output rules match cr_close_evaluate_recipes.
 * Keep the same catalog snapshot and library_id to reproduce a match prediction.
 */
CR_CLOSE_API int cr_close_evaluate_library_recipes(const CRLibraryPredictRequest* request,
                                                   CRPredictResult* result);

/* Explicit working-set APIs retained for existing integrations. New callers
 * should prefer the library_id-based requests above for direct library choice.
 */
struct CRCatalogMatchRequest {
    size_t struct_size;          /* sizeof(CRCatalogMatchRequest) */
    const CRMaterialCatalog* catalog;
    const uint64_t* material_ids; /* SMART: candidates; FIXED: allowed palette */
    unsigned int material_count; /* SMART: 1..16; FIXED: 1..4, unique IDs */
    const CRMatchTarget* targets;
    unsigned int target_count;
    int mode;                    /* CR_MATCH_MODE_* */
    unsigned int max_materials;  /* SMART: 1..4; FIXED: ignored */
};

/* Same search, scoring, capacities and outputs as cr_close_match_palette.
 * Material order and tie breaks follow material_ids, not catalog enumeration.
 * All selected IDs must belong to one material library. Mixing libraries fails
 * with CR_MATCH_LIBRARY_MISMATCH before any color-array entries are written.
 * The host additionally filters printer/process/material-family compatibility.
 */
CR_CLOSE_API int cr_close_match_catalog_palette(const CRCatalogMatchRequest* request,
                                               CRMatchResult* result);

struct CRCatalogPredictRequest {
    size_t struct_size;           /* sizeof(CRCatalogPredictRequest) */
    const CRMaterialCatalog* catalog;
    const uint64_t* material_ids; /* compatible working set, 1..16 unique IDs */
    unsigned int material_count;
    const CRMatchRecipe* recipes;
    unsigned int recipe_count;
};

/* Same batch/per-item errors as cr_close_evaluate_recipes. Pass the same catalog
 * snapshot and material IDs used for matching to keep prediction consistent.
 * The entire working set must belong to one material library; a mixed set fails
 * with CR_MATCH_LIBRARY_MISMATCH and writes no prediction-array entries.
 */
CR_CLOSE_API int cr_close_evaluate_catalog_recipes(const CRCatalogPredictRequest* request,
                                                  CRPredictResult* result);


/* Resource-aware color operations. These resolve product colors by SKU and
 * material, and use measured recipes before spectra and polynomial fallback.
 * Product display colors come only from <resources>/profiles/Creality/filament/
 * filaments_color.json: data entries with one valid RGB/RGBA color and a unique,
 * unambiguous SKU. Missing product colors keep the spectral/original fallback.
 * Explicit catalog snapshots use the same layout relative to the parent of
 * their filament_mixing directory; no global palette is mixed into that snapshot.
 * Unknown/ambiguous HEX identities are preserved; all buffers are caller owned.
 * display_pure selects pure prediction output; matching independently uses
 * the closer official/own color or direct spectrum Lab for pure scoring.
 * These resource-aware HEX operations retain the slicer degree-4 polynomial
 * fallback for unmeasured custom colors; stateless layer 4 retains its documented
 * symmetric quadratic model. All searches use CIEDE2000; mixed spectral and
 * measured predictions retain their un-clipped Lab for scoring.
 */
#define CR_MATCH_MODEL_MEASURED 2
struct CRColorPrediction {
    C3dkmSrgb rgb;
    C3dkmLab lab;
    int mix_model;
};
CR_CLOSE_API void cr_close_set_color_cache_dir(const char* path);
CR_CLOSE_API int cr_close_resolve_color_hex(const char* hex, const char* material,
                                           int display, char* out_hex);
CR_CLOSE_API int cr_close_resolve_color_hexes(const char* const* hexes, unsigned int count,
                                             const char* material, int display, char (*out_hexes)[8]);
CR_CLOSE_API int cr_close_lookup_color_spectrum(const char* hex, const char* material,
                                               double* out_spectrum);
CR_CLOSE_API int cr_close_get_display_color_for_sku(const char* sku, char* out_hex);
CR_CLOSE_API int cr_close_predict_color_hexes(const char* const* hexes, const int* weights,
                                             unsigned int count, const char* material,
                                             int display_pure, CRColorPrediction* out_prediction);
/* Physical entries must already be filtered for project eligibility. Grouping,
 * color deduplication, 5% pair/triple search and measured scoring live here.
 * include_pure=0 excludes target-identical colors and searches mixtures only.
 * include_pure=1 also searches 100% colors. At most 1024 input filaments.
 */
CR_CLOSE_API int cr_close_recommend_material_colors(C3dkmSrgb target,
    const CRCloseFilament* filaments, unsigned int filament_count, int include_pure,
    C3dRecipeResult* out_result);
/* The host has already filtered these entries as mutually compatible. Search
 * them as one palette while retaining each entry's original type/name/spectrum
 * for product identity. The grouped entry point above keeps exact-type groups.
 */
CR_CLOSE_API int cr_close_recommend_compatible_material_colors(C3dkmSrgb target,
    const CRCloseFilament* filaments, unsigned int filament_count, int include_pure,
    C3dRecipeResult* out_result);
CR_CLOSE_API int cr_close_double_wall_composite_hex(const char* outer, const char* inner,
    double transmittance, char* out_hex);
CR_CLOSE_API int cr_close_double_wall_inner_target_hex(const char* target, const char* outer,
    double transmittance, char* out_hex);
CR_CLOSE_API double cr_close_double_wall_transmittance_from_td(double td, double thickness);
CR_CLOSE_API double cr_close_double_wall_default_transmittance(double thickness);
CR_CLOSE_API double cr_close_double_wall_transmittance(const char* outer, double thickness,
    const char* material, double default_value);

#ifdef __cplusplus
}
#endif

#endif /* CR_KM_RECIPE_H */
