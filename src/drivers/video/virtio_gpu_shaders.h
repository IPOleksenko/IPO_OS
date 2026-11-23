#ifndef IPO_VIRTIO_GPU_SHADERS_H
#define IPO_VIRTIO_GPU_SHADERS_H

/* Standard VirGL TGSI vertex & fragment shaders matching ipo_gpu_vertex_t (48B):
 *   IN[0] = (px, py, pz, 1.0)
 *   IN[1] = (nx, ny, nz, 1.0)
 *   IN[2] = (u,  v,  0.0, 1.0)
 *   IN[3] = (r,  g,  b,  a)
 */

static const char *const k_tgsi_vs_quad2d =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL IN[2]\n"
    "DCL IN[3]\n"
    "DCL OUT[0], POSITION\n"
    "DCL OUT[1], COLOR\n"
    "DCL OUT[2], GENERIC[0]\n"
    "MOV OUT[0], IN[0]\n"
    "MOV OUT[1], IN[3]\n"
    "MOV OUT[2], IN[2]\n"
    "END\n";

static const char *const k_tgsi_fs_solid2d =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[0], COLOR, COLOR\n"
    "DCL OUT[0], COLOR\n"
    "MOV OUT[0], IN[0]\n"
    "END\n";

static const char *const k_tgsi_fs_quad2d =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[0], COLOR, COLOR\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0]\n"
    "TEX TEMP[0], IN[1], SAMP[0], 2D\n"
    "MUL OUT[0], TEMP[0], IN[0]\n"
    "END\n";

/* FS_BLOOM_EXTRACT: CONST[0] = (threshold, inv_knee, boost, max_clamp) */
static const char *const k_tgsi_fs_bloom_extract =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL CONST[0]\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0..2]\n"
    "IMM FLT32 { 0.0, 1.0, 0.2126, 0.7152 }\n"
    "IMM FLT32 { 0.0722, 0.0001, 0.0, 0.0 }\n"
    "TEX TEMP[0], IN[1], SAMP[0], 2D\n"
    "MAX TEMP[0].xyz, TEMP[0], IMM[0].xxxx\n"
    "MOV TEMP[1].x, IMM[0].zzzz\n"
    "MOV TEMP[1].y, IMM[0].wwww\n"
    "MOV TEMP[1].z, IMM[1].xxxx\n"
    "DP3 TEMP[2].x, TEMP[0], TEMP[1]\n"
    "SUB TEMP[2].y, TEMP[2].xxxx, CONST[0].xxxx\n"
    "MUL TEMP[2].y, TEMP[2].yyyy, CONST[0].yyyy\n"
    "MAX TEMP[2].y, TEMP[2].yyyy, IMM[0].xxxx\n"
    "MIN TEMP[2].y, TEMP[2].yyyy, IMM[0].yyyy\n"
    "MUL TEMP[2].y, TEMP[2].yyyy, CONST[0].zzzz\n"
    "MUL TEMP[0].xyz, TEMP[0], TEMP[2].yyyy\n"
    "MIN TEMP[0].xyz, TEMP[0], CONST[0].wwww\n"
    "MOV TEMP[0].w, IMM[0].yyyy\n"
    "MOV OUT[0], TEMP[0]\n"
    "END\n";

/* FS_BLOOM_BLUR: 5-tap bilinear separable 9x9 Gaussian blur; CONST[0] = (dx, dy, 0, 0) */
static const char *const k_tgsi_fs_bloom_blur =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL CONST[0]\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0..3]\n"
    "IMM FLT32 { 0.22702703, 0.31621622, 0.07027027, 1.38461538 }\n"
    "IMM FLT32 { 3.23076923, -1.38461538, -3.23076923, 1.0 }\n"
    "TEX TEMP[0], IN[1], SAMP[0], 2D\n"
    "MUL TEMP[0].xyz, TEMP[0], IMM[0].xxxx\n"
    "MAD TEMP[1].xy, CONST[0], IMM[0].wwww, IN[1]\n"
    "TEX TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[0].xyz, TEMP[2], IMM[0].yyyy, TEMP[0]\n"
    "MAD TEMP[1].xy, CONST[0], IMM[1].yyyy, IN[1]\n"
    "TEX TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[0].xyz, TEMP[2], IMM[0].yyyy, TEMP[0]\n"
    "MAD TEMP[1].xy, CONST[0], IMM[1].xxxx, IN[1]\n"
    "TEX TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[0].xyz, TEMP[2], IMM[0].zzzz, TEMP[0]\n"
    "MAD TEMP[1].xy, CONST[0], IMM[1].zzzz, IN[1]\n"
    "TEX TEMP[2], TEMP[1], SAMP[0], 2D\n"
    "MAD TEMP[0].xyz, TEMP[2], IMM[0].zzzz, TEMP[0]\n"
    "MOV TEMP[0].w, IMM[1].wwww\n"
    "MOV OUT[0], TEMP[0]\n"
    "END\n";

/* FS_TONEMAP (Cine Post-FX):
 *   CONST[0] = (exposure, op [0=none,1=clamp,2=reinhard,3=aces], srgb_gamma, 0)
 *   CONST[1] = (bloom_strength, inv_w, inv_h, vignette_strength)
 */
#define TM_PERCEPTUAL_LUMA(out_s, rgb_reg, tmp_reg) \
    "  DP3 " tmp_reg ".x, " rgb_reg ", TEMP[3]\n" \
    "  MAX " tmp_reg ".x, " tmp_reg ".xxxx, IMM[2].xxxx\n" \
    "  MUL " tmp_reg ".x, " tmp_reg ".xxxx, CONST[0].xxxx\n" \
    "  ADD " tmp_reg ".y, " tmp_reg ".xxxx, IMM[0].yyyy\n" \
    "  RCP " tmp_reg ".y, " tmp_reg ".yyyy\n" \
    "  MUL " tmp_reg ".x, " tmp_reg ".xxxx, " tmp_reg ".yyyy\n" \
    "  MAX " tmp_reg ".x, " tmp_reg ".xxxx, IMM[2].xxxx\n" \
    "  RSQ " tmp_reg ".y, " tmp_reg ".xxxx\n" \
    "  MUL " out_s ", " tmp_reg ".xxxx, " tmp_reg ".yyyy\n"

#define TM_FINISH_RGB(rgb_reg, bloom_reg, t1, t2) \
    "  SGT " t1 ".x, CONST[1].xxxx, IMM[2].xxxx\n" \
    "  IF " t1 ".xxxx\n" \
    "    MAD " rgb_reg ".xyz, " bloom_reg ", CONST[1].xxxx, " rgb_reg "\n" \
    "  ENDIF\n" \
    "  MUL " rgb_reg ".xyz, " rgb_reg ", CONST[0].xxxx\n" \
    "  MAX " rgb_reg ".xyz, " rgb_reg ", IMM[0].xxxx\n" \
    "  SGE " t1 ".x, CONST[0].yyyy, IMM[2].zzzz\n" \
    "  IF " t1 ".xxxx\n" \
    "    MAD " t1 ".xyz, " rgb_reg ", IMM[0].zzzz, IMM[0].wwww\n" \
    "    MUL " t1 ".xyz, " rgb_reg ", " t1 "\n" \
    "    MAD " t2 ".xyz, " rgb_reg ", IMM[1].xxxx, IMM[1].yyyy\n" \
    "    MAD " t2 ".xyz, " rgb_reg ", " t2 ", IMM[1].zzzz\n" \
    "    RCP " t2 ".x, " t2 ".xxxx\n" \
    "    RCP " t2 ".y, " t2 ".yyyy\n" \
    "    RCP " t2 ".z, " t2 ".zzzz\n" \
    "    MUL " rgb_reg ".xyz, " t1 ", " t2 "\n" \
    "  ELSE\n" \
    "    SGE " t1 ".y, CONST[0].yyyy, IMM[2].yyyy\n" \
    "    IF " t1 ".yyyy\n" \
    "      ADD " t2 ".xyz, " rgb_reg ", IMM[0].yyyy\n" \
    "      RCP " t2 ".x, " t2 ".xxxx\n" \
    "      RCP " t2 ".y, " t2 ".yyyy\n" \
    "      RCP " t2 ".z, " t2 ".zzzz\n" \
    "      MUL " rgb_reg ".xyz, " rgb_reg ", " t2 "\n" \
    "    ENDIF\n" \
    "  ENDIF\n" \
    "  MIN " rgb_reg ".xyz, " rgb_reg ", IMM[0].yyyy\n" \
    "  MAX " rgb_reg ".xyz, " rgb_reg ", IMM[0].xxxx\n" \
    "  SGE " t1 ".w, CONST[0].zzzz, IMM[2].wwww\n" \
    "  IF " t1 ".wwww\n" \
    "    POW " rgb_reg ".x, " rgb_reg ".xxxx, IMM[1].wwww\n" \
    "    POW " rgb_reg ".y, " rgb_reg ".yyyy, IMM[1].wwww\n" \
    "    POW " rgb_reg ".z, " rgb_reg ".zzzz, IMM[1].wwww\n" \
    "  ENDIF\n"

static const char *const k_tgsi_fs_tonemap =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[0], COLOR, COLOR\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL CONST[0..1]\n"
    "DCL SAMP[0]\n"
    "DCL SAMP[1]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL SVIEW[1], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0..15]\n"
    "IMM FLT32 { 0.0, 1.0, 2.51, 0.03 }\n"
    "IMM FLT32 { 2.43, 0.59, 0.14, 0.45454545 }\n"
    "IMM FLT32 { 0.0001, 1.5, 2.5, 0.5 }\n"
    "IMM FLT32 { 1.0, 0.299, 0.587, 0.114 }\n"
    "IMM FLT32 { 0.015625, 0.036, 0.80, 0.45 }\n"
    "IMM FLT32 { 53.68, 4.66, 0.0028, -0.0014 }\n"
    "IMM FLT32 { 0.09, 0.25, 3.0, -3.0 }\n"
    "IMM FLT32 { 1.12, -0.12, 0.0, 0.0 }\n"
    "TEX TEMP[0], IN[1], SAMP[0], 2D\n"
    "MOV TEMP[15], IMM[0].xxxx\n"
    "SGT TEMP[1].x, CONST[1].xxxx, IMM[2].xxxx\n"
    "IF TEMP[1].xxxx\n"
    "  TEX TEMP[15], IN[1], SAMP[1], 2D\n"
    "ENDIF\n"
    "MOV TEMP[11], TEMP[0]\n"
    TM_FINISH_RGB("TEMP[0]", "TEMP[15]", "TEMP[12]", "TEMP[13]")
    /* Perceptual 8-neighbor FXAA in tone-mapped display luminance space when inv_w > 0.0001 */
    "SGT TEMP[1].x, CONST[1].yyyy, IMM[2].xxxx\n"
    "IF TEMP[1].xxxx\n"
    "  MOV TEMP[3].x, IMM[3].yyyy\n"
    "  MOV TEMP[3].y, IMM[3].zzzz\n"
    "  MOV TEMP[3].z, IMM[3].wwww\n"
    TM_PERCEPTUAL_LUMA("TEMP[4].x", "TEMP[11]", "TEMP[6]") /* lc */
    /* Sample NW, NE, SE, SW at 1.0 texel step */
    "  SUB TEMP[5].x, IN[1].xxxx, CONST[1].yyyy\n"
    "  SUB TEMP[5].y, IN[1].yyyy, CONST[1].zzzz\n"
    "  TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    TM_PERCEPTUAL_LUMA("TEMP[4].y", "TEMP[6]", "TEMP[7]")  /* lnw */
    "  ADD TEMP[5].x, IN[1].xxxx, CONST[1].yyyy\n"
    "  TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    TM_PERCEPTUAL_LUMA("TEMP[4].z", "TEMP[6]", "TEMP[7]")  /* lne */
    "  ADD TEMP[5].y, IN[1].yyyy, CONST[1].zzzz\n"
    "  TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    TM_PERCEPTUAL_LUMA("TEMP[4].w", "TEMP[6]", "TEMP[7]")  /* lse */
    "  SUB TEMP[5].x, IN[1].xxxx, CONST[1].yyyy\n"
    "  TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    TM_PERCEPTUAL_LUMA("TEMP[6].w", "TEMP[6]", "TEMP[7]")  /* lsw */
    /* Range across C and diagonals (or N/S/E/W + diagonals) */
    "  MAX TEMP[7].x, TEMP[4].yyyy, TEMP[4].zzzz\n"
    "  MAX TEMP[7].y, TEMP[4].wwww, TEMP[6].wwww\n"
    "  MAX TEMP[7].x, TEMP[7].xxxx, TEMP[7].yyyy\n"
    "  MAX TEMP[7].x, TEMP[7].xxxx, TEMP[4].xxxx\n"
    "  MIN TEMP[7].y, TEMP[4].yyyy, TEMP[4].zzzz\n"
    "  MIN TEMP[7].z, TEMP[4].wwww, TEMP[6].wwww\n"
    "  MIN TEMP[7].y, TEMP[7].yyyy, TEMP[7].zzzz\n"
    "  MIN TEMP[7].y, TEMP[7].yyyy, TEMP[4].xxxx\n"
    "  SUB TEMP[7].z, TEMP[7].xxxx, TEMP[7].yyyy\n" /* range */
    "  MUL TEMP[7].w, TEMP[7].xxxx, IMM[6].xxxx\n"
    "  MAX TEMP[7].w, TEMP[7].wwww, IMM[4].yyyy\n"
    "  SGT TEMP[7].w, TEMP[7].zzzz, TEMP[7].wwww\n"
    "  IF TEMP[7].wwww\n"
    /* Edge tangent vector dir.x = -((nw+ne)-(sw+se)), dir.y = (nw+sw)-(ne+se) */
    "    ADD TEMP[8].x, TEMP[4].yyyy, TEMP[4].zzzz\n"
    "    ADD TEMP[8].y, TEMP[6].wwww, TEMP[4].wwww\n"
    "    SUB TEMP[9].x, TEMP[8].yyyy, TEMP[8].xxxx\n"
    "    ADD TEMP[8].x, TEMP[4].yyyy, TEMP[6].wwww\n"
    "    ADD TEMP[8].y, TEMP[4].zzzz, TEMP[4].wwww\n"
    "    SUB TEMP[9].y, TEMP[8].xxxx, TEMP[8].yyyy\n"
    "    ABS TEMP[8].x, TEMP[9].xxxx\n"
    "    ABS TEMP[8].y, TEMP[9].yyyy\n"
    "    ADD TEMP[8].z, TEMP[8].xxxx, TEMP[8].yyyy\n"
    "    MUL TEMP[8].z, TEMP[8].zzzz, IMM[6].yyyy\n"
    "    MAX TEMP[8].z, TEMP[8].zzzz, IMM[4].xxxx\n"
    "    MIN TEMP[8].w, TEMP[8].xxxx, TEMP[8].yyyy\n"
    "    ADD TEMP[8].w, TEMP[8].wwww, TEMP[8].zzzz\n"
    "    RCP TEMP[8].w, TEMP[8].wwww\n"
    "    MUL TEMP[9].xy, TEMP[9], TEMP[8].wwww\n"
    "    MAX TEMP[9].x, TEMP[9].xxxx, IMM[6].wwww\n"
    "    MIN TEMP[9].x, TEMP[9].xxxx, IMM[6].zzzz\n"
    "    MAX TEMP[9].y, TEMP[9].yyyy, IMM[6].wwww\n"
    "    MIN TEMP[9].y, TEMP[9].yyyy, IMM[6].zzzz\n"
    "    MUL TEMP[9].x, TEMP[9].xxxx, CONST[1].yyyy\n"
    "    MUL TEMP[9].y, TEMP[9].yyyy, CONST[1].zzzz\n"
    /* Inner pair (uv +/- dir * 0.25) blended in linear HDR */
    "    MUL TEMP[8].xy, TEMP[9], IMM[6].yyyy\n" /* dir * 0.25 */
    "    ADD TEMP[5].xy, IN[1], TEMP[8]\n"
    "    TEX TEMP[10], TEMP[5], SAMP[0], 2D\n"
    "    SUB TEMP[5].xy, IN[1], TEMP[8]\n"
    "    TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    "    ADD TEMP[10].xyz, TEMP[10], TEMP[6]\n"
    "    MUL TEMP[10].xyz, TEMP[10], IMM[2].wwww\n"
    /* Outer pair (uv +/- dir * 0.50) blended in linear HDR */
    "    MAD TEMP[5].xy, TEMP[9], IMM[2].wwww, IN[1]\n"
    "    TEX TEMP[14], TEMP[5], SAMP[0], 2D\n"
    "    MUL TEMP[8].xy, TEMP[9], IMM[2].wwww\n"
    "    SUB TEMP[5].xy, IN[1], TEMP[8]\n"
    "    TEX TEMP[6], TEMP[5], SAMP[0], 2D\n"
    "    ADD TEMP[14].xyz, TEMP[14], TEMP[6]\n"
    "    MUL TEMP[14].xyz, TEMP[14], IMM[2].wwww\n"
    "    ADD TEMP[14].xyz, TEMP[14], TEMP[10]\n"
    "    MUL TEMP[14].xyz, TEMP[14], IMM[2].wwww\n" /* 4-tap avgB */
    /* Choose avgB if its perceptual luma lies within [lmin, lmax], else inner avgA; single TM_FINISH_RGB */
    TM_PERCEPTUAL_LUMA("TEMP[8].z", "TEMP[14]", "TEMP[12]")
    "    SLT TEMP[12].x, TEMP[8].zzzz, TEMP[7].yyyy\n"
    "    SGT TEMP[12].y, TEMP[8].zzzz, TEMP[7].xxxx\n"
    "    ADD TEMP[12].x, TEMP[12].xxxx, TEMP[12].yyyy\n"
    "    SGT TEMP[12].x, TEMP[12].xxxx, IMM[2].wwww\n"
    "    IF TEMP[12].xxxx\n"
    "      MOV TEMP[0].xyz, TEMP[10]\n"
    "    ELSE\n"
    "      MOV TEMP[0].xyz, TEMP[14]\n"
    "    ENDIF\n"
    TM_FINISH_RGB("TEMP[0]", "TEMP[15]", "TEMP[12]", "TEMP[13]")
    "  ENDIF\n"
    "ENDIF\n"
    /* Radial photographic vignette + micro IGN dither applied after FXAA */
    "SGT TEMP[1].x, CONST[1].wwww, IMM[2].xxxx\n"
    "IF TEMP[1].xxxx\n"
    "  SUB TEMP[2].xy, IN[1], IMM[2].wwww\n"
    "  MUL TEMP[2].xy, TEMP[2], TEMP[2]\n"
    "  ADD TEMP[2].x, TEMP[2].xxxx, TEMP[2].yyyy\n"
    "  MUL TEMP[2].x, TEMP[2].xxxx, CONST[1].wwww\n"
    "  SUB TEMP[2].x, IMM[0].yyyy, TEMP[2].xxxx\n"
    "  MAX TEMP[2].x, TEMP[2].xxxx, IMM[4].wwww\n"
    "  MUL TEMP[0].xyz, TEMP[0], TEMP[2].xxxx\n"
    "ENDIF\n"
    "SGE TEMP[1].w, CONST[0].zzzz, IMM[2].wwww\n"
    "IF TEMP[1].wwww\n"
    "  MUL TEMP[2].x, IN[1].xxxx, IMM[5].xxxx\n"
    "  MAD TEMP[2].x, IN[1].yyyy, IMM[5].yyyy, TEMP[2].xxxx\n"
    "  FRC TEMP[2].x, TEMP[2].xxxx\n"
    "  MAD TEMP[2].x, TEMP[2].xxxx, IMM[5].zzzz, IMM[5].wwww\n"
    "  ADD TEMP[0].xyz, TEMP[0], TEMP[2].xxxx\n"
    "  MIN TEMP[0].xyz, TEMP[0], IMM[0].yyyy\n"
    "  MAX TEMP[0].xyz, TEMP[0], IMM[0].xxxx\n"
    "ENDIF\n"
    "MUL TEMP[0].w, TEMP[0].wwww, IN[0].wwww\n"
    "MOV OUT[0], TEMP[0]\n"
    "END\n";

#undef TM_PERCEPTUAL_LUMA
#undef TM_FINISH_RGB

/* VS_STD3D:
 *   CONST[0..3] = MVP (row-major rows 0..3)
 *   CONST[4..7] = MV  (row-major rows 0..3)
 *   CONST[8..10] = NormalMatrix rows 0..2 (3x3 in xyz)
 */
static const char *const k_tgsi_vs_std3d =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL IN[1]\n"
    "DCL IN[2]\n"
    "DCL IN[3]\n"
    "DCL CONST[0..11]\n"
    "DCL OUT[0], POSITION\n"
    "DCL OUT[1], COLOR\n"
    "DCL OUT[2], GENERIC[0]\n"
    "DCL OUT[3], GENERIC[1]\n"
    "DCL OUT[4], GENERIC[2]\n"
    "DCL TEMP[0..1]\n"
    "DP4 OUT[0].x, CONST[0], IN[0]\n"
    "DP4 OUT[0].y, CONST[1], IN[0]\n"
    "DP4 OUT[0].z, CONST[2], IN[0]\n"
    "DP4 OUT[0].w, CONST[3], IN[0]\n"
    "MOV OUT[1], IN[3]\n"
    "MOV OUT[2], IN[2]\n"
    "DP4 OUT[3].x, CONST[4], IN[0]\n"
    "DP4 OUT[3].y, CONST[5], IN[0]\n"
    "DP4 OUT[3].z, CONST[6], IN[0]\n"
    "DP4 OUT[3].w, CONST[7], IN[0]\n"
    "DP3 TEMP[0].x, CONST[8], IN[1]\n"
    "DP3 TEMP[0].y, CONST[9], IN[1]\n"
    "DP3 TEMP[0].z, CONST[10], IN[1]\n"
    "MOV TEMP[0].w, IN[0].wwww\n"
    "MOV OUT[4], TEMP[0]\n"
    "END\n";

/* FS_STD3D: Per-pixel Blinn-Phong lighting (up to 4 dynamic lights for compact uniform block) + Texture + Fog + Alpha Test
 *   CONST[0] = (tex_enable, lighting_enable, fog_enable, alpha_test_enable)
 *   CONST[1] = (fog_start, fog_inv_range, alpha_ref, color_material)
 *   CONST[2] = fog_color (r, g, b, a)
 *   CONST[3] = base_amb_emissive (r, g, b, shininess)
 *   CONST[4] = mat_diffuse (r, g, b, a)
 *   CONST[5] = mat_specular (r, g, b, num_lights)
 *   CONST[6 + i*4 + 0] = light[i].pos (eye x, y, z, w)
 *   CONST[6 + i*4 + 1] = light[i].diffuse (r, g, b, const_att)
 *   CONST[6 + i*4 + 2] = light[i].specular (r, g, b, lin_att)
 *   CONST[6 + i*4 + 3] = light[i].ambient (r, g, b, quad_att)
 *   (Supports i = 0..7 => CONST[6..37])
 */
#define STD3D_LIGHT_BLOCK(idx, c0, c1, c2, c3, fimm) \
    "  SGT TEMP[4].x, CONST[5].wwww, " fimm "\n" \
    "  IF TEMP[4].xxxx\n" \
    "    SNE TEMP[4].y, CONST[" #c0 "].wwww, IMM[0].xxxx\n" \
    "    IF TEMP[4].yyyy\n" \
    "      SUB TEMP[5].xyz, CONST[" #c0 "], IN[2]\n" \
    "      DP3 TEMP[4].z, TEMP[5], TEMP[5]\n" \
    "      MAX TEMP[4].z, TEMP[4].zzzz, IMM[1].xxxx\n" \
    "      RSQ TEMP[4].w, TEMP[4].zzzz\n" \
    "      MUL TEMP[5].xyz, TEMP[5], TEMP[4].wwww\n" \
    "      MUL TEMP[6].x, TEMP[4].zzzz, TEMP[4].wwww\n" \
    "      MAD TEMP[6].y, TEMP[6].xxxx, CONST[" #c2 "].wwww, CONST[" #c1 "].wwww\n" \
    "      MAD TEMP[6].y, TEMP[4].zzzz, CONST[" #c3 "].wwww, TEMP[6].yyyy\n" \
    "      MAX TEMP[6].y, TEMP[6].yyyy, IMM[0].yyyy\n" \
    "      RCP TEMP[6].z, TEMP[6].yyyy\n" \
    "    ELSE\n" \
    "      DP3 TEMP[4].z, CONST[" #c0 "], CONST[" #c0 "]\n" \
    "      MAX TEMP[4].z, TEMP[4].zzzz, IMM[1].xxxx\n" \
    "      RSQ TEMP[4].w, TEMP[4].zzzz\n" \
    "      MUL TEMP[5].xyz, CONST[" #c0 "], TEMP[4].wwww\n" \
    "      MOV TEMP[6].z, IMM[0].yyyy\n" \
    "    ENDIF\n" \
    "    DP3 TEMP[6].w, TEMP[1], TEMP[5]\n" \
    "    MAX TEMP[6].w, TEMP[6].wwww, IMM[0].xxxx\n" \
    "    MUL TEMP[7].xyz, CONST[" #c3 "], TEMP[3]\n" \
    "    MUL TEMP[8].xyz, CONST[" #c1 "], TEMP[3]\n" \
    "    MAD TEMP[7].xyz, TEMP[8], TEMP[6].wwww, TEMP[7]\n" \
    "    SGT TEMP[6].x, TEMP[6].wwww, IMM[0].xxxx\n" \
    "    SGT TEMP[6].y, CONST[3].wwww, IMM[0].xxxx\n" \
    "    MUL TEMP[6].x, TEMP[6].xxxx, TEMP[6].yyyy\n" \
    "    IF TEMP[6].xxxx\n" \
    "      ADD TEMP[8].xyz, TEMP[5], TEMP[2]\n" \
    "      DP3 TEMP[8].w, TEMP[8], TEMP[8]\n" \
    "      MAX TEMP[8].w, TEMP[8].wwww, IMM[1].xxxx\n" \
    "      RSQ TEMP[8].w, TEMP[8].wwww\n" \
    "      MUL TEMP[8].xyz, TEMP[8], TEMP[8].wwww\n" \
    "      DP3 TEMP[8].w, TEMP[1], TEMP[8]\n" \
    "      MAX TEMP[8].w, TEMP[8].wwww, IMM[1].xxxx\n" \
    "      POW TEMP[8].w, TEMP[8].wwww, CONST[3].wwww\n" \
    "      MUL TEMP[9].xyz, CONST[" #c2 "], CONST[5]\n" \
    "      MAD TEMP[7].xyz, TEMP[9], TEMP[8].wwww, TEMP[7]\n" \
    "    ENDIF\n" \
    "    MAD TEMP[0].xyz, TEMP[7], TEMP[6].zzzz, TEMP[0]\n" \
    "  ENDIF\n"

static const char *const k_tgsi_fs_std3d =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[0], COLOR, COLOR\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL IN[2], GENERIC[1], PERSPECTIVE\n"
    "DCL IN[3], GENERIC[2], PERSPECTIVE\n"
    "DCL CONST[0..38]\n"
    "DCL SAMP[0]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0..10]\n"
    "IMM FLT32 { 0.0, 1.0, 0.5, 1.5 }\n"
    "IMM FLT32 { 0.000001, 2.5, 3.5, 4.5 }\n"
    "IMM FLT32 { 5.5, 6.5, 7.5, -1.0 }\n"
    "IMM FLT32 { -1.44269504, 0.0, 0.0, 0.0 }\n"
    /* Effective diffuse material color in TEMP[3], TEMP[0] holds output */
    "SGT TEMP[4].x, CONST[1].wwww, IMM[0].zzzz\n"
    "IF TEMP[4].xxxx\n"
    "  MOV TEMP[3], IN[0]\n"
    "ELSE\n"
    "  SGT TEMP[4].y, CONST[0].yyyy, IMM[0].zzzz\n"
    "  IF TEMP[4].yyyy\n"
    "    MOV TEMP[3], CONST[4]\n"
    "  ELSE\n"
    "    MOV TEMP[3], IN[0]\n"
    "  ENDIF\n"
    "ENDIF\n"
    "SGT TEMP[4].x, CONST[0].yyyy, IMM[0].zzzz\n"
    "IF TEMP[4].xxxx\n"
    "  DP3 TEMP[4].y, IN[3], IN[3]\n"
    "  MAX TEMP[4].y, TEMP[4].yyyy, IMM[1].xxxx\n"
    "  RSQ TEMP[4].z, TEMP[4].yyyy\n"
    "  MUL TEMP[1].xyz, IN[3], TEMP[4].zzzz\n"
    "  MUL TEMP[2].xyz, IN[2], IMM[2].wwww\n"
    "  DP3 TEMP[4].y, TEMP[2], TEMP[2]\n"
    "  MAX TEMP[4].y, TEMP[4].yyyy, IMM[1].xxxx\n"
    "  RSQ TEMP[4].z, TEMP[4].yyyy\n"
    "  MUL TEMP[2].xyz, TEMP[2], TEMP[4].zzzz\n"
    "  MUL TEMP[0].xyz, CONST[3], TEMP[3]\n"
    "  MOV TEMP[0].w, TEMP[3].wwww\n"
    STD3D_LIGHT_BLOCK(0, 6,  7,  8,  9,  "IMM[0].zzzz")
    STD3D_LIGHT_BLOCK(1, 10, 11, 12, 13, "IMM[0].wwww")
    STD3D_LIGHT_BLOCK(2, 14, 15, 16, 17, "IMM[1].yyyy")
    STD3D_LIGHT_BLOCK(3, 18, 19, 20, 21, "IMM[1].zzzz")
    STD3D_LIGHT_BLOCK(4, 22, 23, 24, 25, "IMM[1].wwww")
    STD3D_LIGHT_BLOCK(5, 26, 27, 28, 29, "IMM[2].xxxx")
    STD3D_LIGHT_BLOCK(6, 30, 31, 32, 33, "IMM[2].yyyy")
    STD3D_LIGHT_BLOCK(7, 34, 35, 36, 37, "IMM[2].zzzz")
    "  MIN TEMP[0].xyz, TEMP[0], IMM[0].yyyy\n"
    "ELSE\n"
    "  MOV TEMP[0], TEMP[3]\n"
    "ENDIF\n"
    /* Texture modulate */
/* FS_STD3D fragment shader supporting up to 8 lights, fog modes, alpha tests, and texture env.
 *   CONST[0]  = (tex_enable, lighting_enable, fog_enable, alpha_test_enable)
 *   CONST[1]  = (fog_start, fog_inv_range, alpha_ref, color_material)
 *   CONST[2]  = fog_color (r, g, b, a)
 *   CONST[3]  = base_amb_emissive (r, g, b, shininess)
 *   CONST[38] = (alpha_func_mode, fog_mode, fog_density, tex_env_mode)
 */
    "SGT TEMP[4].x, CONST[0].xxxx, IMM[0].zzzz\n"
    "IF TEMP[4].xxxx\n"
    "  TEX TEMP[10], IN[1], SAMP[0], 2D\n"
    "  SGT TEMP[4].y, CONST[38].wwww, IMM[1].yyyy\n" /* > 2.5 => 3 (GL_ADD) */
    "  IF TEMP[4].yyyy\n"
    "    ADD TEMP[0].xyz, TEMP[0], TEMP[10]\n"
    "    MIN TEMP[0].xyz, TEMP[0], IMM[0].yyyy\n"
    "    MUL TEMP[0].w, TEMP[0].wwww, TEMP[10].wwww\n"
    "  ELSE\n"
    "    SGT TEMP[4].y, CONST[38].wwww, IMM[0].wwww\n" /* > 1.5 => 2 (GL_DECAL) */
    "    IF TEMP[4].yyyy\n"
    "      LRP TEMP[0].xyz, TEMP[10].wwww, TEMP[10], TEMP[0]\n"
    "    ELSE\n"
    "      SGT TEMP[4].y, CONST[38].wwww, IMM[0].zzzz\n" /* > 0.5 => 1 (GL_REPLACE) */
    "      IF TEMP[4].yyyy\n"
    "        MOV TEMP[0], TEMP[10]\n"
    "      ELSE\n"
    "        MUL TEMP[0], TEMP[0], TEMP[10]\n"
    "      ENDIF\n"
    "    ENDIF\n"
    "  ENDIF\n"
    "ENDIF\n"
    /* Alpha test (0=GREATER,1=NEVER,2=LESS,3=EQUAL,4=LEQUAL,5=NOTEQUAL,6=GEQUAL,7=ALWAYS) */
    "SGT TEMP[4].x, CONST[0].wwww, IMM[0].zzzz\n"
    "IF TEMP[4].xxxx\n"
    "  SLT TEMP[4].y, CONST[38].xxxx, IMM[0].zzzz\n" /* mode == 0 => default GREATER */
    "  IF TEMP[4].yyyy\n"
    "    SLT TEMP[4].z, CONST[1].zzzz, TEMP[0].wwww\n"
    "  ELSE\n"
    "    SLT TEMP[4].y, CONST[38].xxxx, IMM[0].wwww\n" /* 1: NEVER */
    "    IF TEMP[4].yyyy\n"
    "      MOV TEMP[4].z, IMM[0].xxxx\n"
    "    ELSE\n"
    "      SLT TEMP[4].y, CONST[38].xxxx, IMM[1].yyyy\n" /* 2: LESS */
    "      IF TEMP[4].yyyy\n"
    "        SLT TEMP[4].z, TEMP[0].wwww, CONST[1].zzzz\n"
    "      ELSE\n"
    "        SLT TEMP[4].y, CONST[38].xxxx, IMM[1].zzzz\n" /* 3: EQUAL */
    "        IF TEMP[4].yyyy\n"
    "          SEQ TEMP[4].z, TEMP[0].wwww, CONST[1].zzzz\n"
    "        ELSE\n"
    "          SLT TEMP[4].y, CONST[38].xxxx, IMM[1].wwww\n" /* 4: LEQUAL */
    "          IF TEMP[4].yyyy\n"
    "            SGE TEMP[4].z, CONST[1].zzzz, TEMP[0].wwww\n"
    "          ELSE\n"
    "            SLT TEMP[4].y, CONST[38].xxxx, IMM[2].xxxx\n" /* 5: NOTEQUAL */
    "            IF TEMP[4].yyyy\n"
    "              SNE TEMP[4].z, TEMP[0].wwww, CONST[1].zzzz\n"
    "            ELSE\n"
    "              SLT TEMP[4].y, CONST[38].xxxx, IMM[2].yyyy\n" /* 6: GEQUAL */
    "              IF TEMP[4].yyyy\n"
    "                SGE TEMP[4].z, TEMP[0].wwww, CONST[1].zzzz\n"
    "              ELSE\n" /* 7: ALWAYS */
    "                MOV TEMP[4].z, IMM[0].yyyy\n"
    "              ENDIF\n"
    "            ENDIF\n"
    "          ENDIF\n"
    "        ENDIF\n"
    "      ENDIF\n"
    "    ENDIF\n"
    "  ENDIF\n"
    "  SUB TEMP[4].z, TEMP[4].zzzz, IMM[0].zzzz\n"
    "  KILL_IF TEMP[4].zzzz\n"
    "ENDIF\n"
    /* Fog: 0=LINEAR, 1=EXP, 2=EXP2; CONST[38].z holds density, IMM[3].x = -log2(e) */
    "SGT TEMP[4].x, CONST[0].zzzz, IMM[0].zzzz\n"
    "IF TEMP[4].xxxx\n"
    "  ABS TEMP[4].y, IN[2].zzzz\n"
    "  SGT TEMP[4].x, CONST[38].yyyy, IMM[0].zzzz\n"
    "  IF TEMP[4].xxxx\n"
    "    MUL TEMP[4].y, TEMP[4].yyyy, CONST[38].zzzz\n"
    "    SGT TEMP[4].x, CONST[38].yyyy, IMM[0].wwww\n" /* > 1.5 => GL_EXP2 */
    "    IF TEMP[4].xxxx\n"
    "      MUL TEMP[4].y, TEMP[4].yyyy, TEMP[4].yyyy\n"
    "    ENDIF\n"
    "    MUL TEMP[4].y, TEMP[4].yyyy, IMM[3].xxxx\n"
    "    EX2 TEMP[4].y, TEMP[4].yyyy\n"
    "    SUB TEMP[4].y, IMM[0].yyyy, TEMP[4].yyyy\n"
    "  ELSE\n"
    "    SUB TEMP[4].y, TEMP[4].yyyy, CONST[1].xxxx\n"
    "    MUL TEMP[4].y, TEMP[4].yyyy, CONST[1].yyyy\n"
    "  ENDIF\n"
    "  MAX TEMP[4].y, TEMP[4].yyyy, IMM[0].xxxx\n"
    "  MIN TEMP[4].y, TEMP[4].yyyy, IMM[0].yyyy\n"
    "  LRP TEMP[0].xyz, TEMP[4].yyyy, CONST[2], TEMP[0]\n"
    "ENDIF\n"
    "MOV OUT[0], TEMP[0]\n"
    "END\n";

/* VS_SHADOW / FS_SHADOW: light-space depth pass */
static const char *const k_tgsi_vs_shadow =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL CONST[0..3]\n"
    "DCL OUT[0], POSITION\n"
    "DP4 OUT[0].x, CONST[0], IN[0]\n"
    "DP4 OUT[0].y, CONST[1], IN[0]\n"
    "DP4 OUT[0].z, CONST[2], IN[0]\n"
    "DP4 OUT[0].w, CONST[3], IN[0]\n"
    "END\n";

static const char *const k_tgsi_fs_shadow =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL OUT[0], COLOR\n"
    "IMM FLT32 { 1.0, 1.0, 1.0, 1.0 }\n"
    "MOV OUT[0], IMM[0]\n"
    "END\n";

/* VS_PBR3D:
 *   CONST[0..3] = MVP
 *   CONST[4..7] = Model matrix (world_pos = model * pos; world_norm = model_3x3 * normal)
 *   CONST[8..11] = LightViewProj (shadow coord)
 *   CONST[12..14] = Inverse-transpose Model 3x3 normal matrix rows
 */
static const char *const k_tgsi_vs_pbr3d =
    "VERT\n"
    "DCL IN[0]\n"
    "DCL IN[1]\n"
    "DCL IN[2]\n"
    "DCL IN[3]\n"
    "DCL CONST[0..14]\n"
    "DCL OUT[0], POSITION\n"
    "DCL OUT[1], COLOR\n"
    "DCL OUT[2], GENERIC[0]\n"
    "DCL OUT[3], GENERIC[1]\n"
    "DCL OUT[4], GENERIC[2]\n"
    "DCL OUT[5], GENERIC[3]\n"
    "DP4 OUT[0].x, CONST[0], IN[0]\n"
    "DP4 OUT[0].y, CONST[1], IN[0]\n"
    "DP4 OUT[0].z, CONST[2], IN[0]\n"
    "DP4 OUT[0].w, CONST[3], IN[0]\n"
    "MOV OUT[1], IN[3]\n"
    "MOV OUT[2], IN[2]\n"
    "DP4 OUT[3].x, CONST[4], IN[0]\n"
    "DP4 OUT[3].y, CONST[5], IN[0]\n"
    "DP4 OUT[3].z, CONST[6], IN[0]\n"
    "DP4 OUT[3].w, CONST[7], IN[0]\n"
    "DP3 OUT[4].x, CONST[12], IN[1]\n"
    "DP3 OUT[4].y, CONST[13], IN[1]\n"
    "DP3 OUT[4].z, CONST[14], IN[1]\n"
    "MOV OUT[4].w, IN[0].wwww\n"
    "DP4 OUT[5].x, CONST[8], IN[0]\n"
    "DP4 OUT[5].y, CONST[9], IN[0]\n"
    "DP4 OUT[5].z, CONST[10], IN[0]\n"
    "DP4 OUT[5].w, CONST[11], IN[0]\n"
    "END\n";

/* FS_PBR3D: Linear HDR Cook-Torrance GGX PBR + Dual Octahedral HDRI + Clearcoat + 9-Tap PCF Shadow + Spec AO
 *   CONST[0] = (cam_x, cam_y, cam_z, env_reflectivity)
 *   CONST[1] = (metallic, roughness, clearcoat, ao)
 *   CONST[2] = (albedo_r, albedo_g, albedo_b, tex_enable)
 *   CONST[3] = (emissive_r, emissive_g, emissive_b, shadow_enable)
 *   CONST[4] = (amb_sky_r, amb_sky_g, amb_sky_b, num_lights)
 *   CONST[5] = (amb_ground_r, amb_ground_g, amb_ground_b, shadow_bias)
 *   CONST[6 + i*2 + 0] = light[i].pos_or_dir (x, y, z, is_point)
 *   CONST[6 + i*2 + 1] = light[i].radiance   (r, g, b, 0)
 *   (i = 0..7 => CONST[6..21])
 *   CONST[22] = (env_tex_enable, shadow_texel_size, brushed_micro_enable, shadow_floor)
 */
#define PBR_LIGHT_BLOCK(cpos, crgb, idx_thresh) \
    "SGT TEMP[10].x, CONST[4].wwww, " idx_thresh "\n" \
    "IF TEMP[10].xxxx\n" \
    "  SNE TEMP[10].y, CONST[" #cpos "].wwww, IMM[0].xxxx\n" \
    "  IF TEMP[10].yyyy\n" \
    "    SUB TEMP[11].xyz, CONST[" #cpos "], IN[2]\n" \
    "    DP3 TEMP[10].z, TEMP[11], TEMP[11]\n" \
    "    MAX TEMP[10].z, TEMP[10].zzzz, IMM[1].yyyy\n" \
    "    RSQ TEMP[10].w, TEMP[10].zzzz\n" \
    "    MUL TEMP[11].xyz, TEMP[11], TEMP[10].wwww\n" \
    "    MUL TEMP[12].x, TEMP[10].zzzz, TEMP[10].wwww\n" \
    "    MAD TEMP[12].y, TEMP[12].xxxx, IMM[2].zzzz, IMM[0].yyyy\n" \
    "    MAD TEMP[12].y, TEMP[10].zzzz, IMM[2].wwww, TEMP[12].yyyy\n" \
    "    RCP TEMP[12].y, TEMP[12].yyyy\n" \
    "  ELSE\n" \
    "    DP3 TEMP[10].z, CONST[" #cpos "], CONST[" #cpos "]\n" \
    "    MAX TEMP[10].z, TEMP[10].zzzz, IMM[1].yyyy\n" \
    "    RSQ TEMP[10].w, TEMP[10].zzzz\n" \
    "    MUL TEMP[11].xyz, CONST[" #cpos "], TEMP[10].wwww\n" \
    "    MOV TEMP[12].y, IMM[0].yyyy\n" \
    "  ENDIF\n" \
    "  DP3 TEMP[12].z, TEMP[0], TEMP[11]\n" \
    "  MAX TEMP[12].z, TEMP[12].zzzz, IMM[0].xxxx\n" \
    "  MIN TEMP[12].z, TEMP[12].zzzz, IMM[0].yyyy\n" \
    "  SGT TEMP[12].w, TEMP[12].zzzz, IMM[0].xxxx\n" \
    "  IF TEMP[12].wwww\n" \
    "    ADD TEMP[13].xyz, TEMP[11], TEMP[1]\n" \
    "    DP3 TEMP[13].w, TEMP[13], TEMP[13]\n" \
    "    MAX TEMP[13].w, TEMP[13].wwww, IMM[1].yyyy\n" \
    "    RSQ TEMP[13].w, TEMP[13].wwww\n" \
    "    MUL TEMP[13].xyz, TEMP[13], TEMP[13].wwww\n" \
    "    DP3 TEMP[14].x, TEMP[0], TEMP[13]\n" \
    "    MAX TEMP[14].x, TEMP[14].xxxx, IMM[0].xxxx\n" \
    "    MUL TEMP[14].y, TEMP[14].xxxx, TEMP[14].xxxx\n" \
    /* GGX D = a2 / (pi * ((NdotH^2)*(a2-1)+1)^2) */ \
    "    SUB TEMP[14].z, TEMP[4].yyyy, IMM[0].yyyy\n" \
    "    MAD TEMP[14].z, TEMP[14].yyyy, TEMP[14].zzzz, IMM[0].yyyy\n" \
    "    MUL TEMP[14].z, TEMP[14].zzzz, TEMP[14].zzzz\n" \
    "    MAX TEMP[14].z, TEMP[14].zzzz, IMM[1].yyyy\n" \
    "    MUL TEMP[14].z, TEMP[14].zzzz, IMM[3].xxxx\n" \
    "    RCP TEMP[14].z, TEMP[14].zzzz\n" \
    "    MUL TEMP[14].z, TEMP[4].yyyy, TEMP[14].zzzz\n" \
    /* Schlick G = Gv * Gl, clamped denominator */ \
    "    MAD TEMP[14].w, TEMP[12].zzzz, TEMP[4].wwww, TEMP[4].zzzz\n" \
    "    RCP TEMP[14].w, TEMP[14].wwww\n" \
    "    MUL TEMP[14].w, TEMP[12].zzzz, TEMP[14].wwww\n" \
    "    MUL TEMP[14].w, TEMP[14].wwww, TEMP[5].xxxx\n" \
    "    MUL TEMP[15].x, TEMP[14].zzzz, TEMP[14].wwww\n" \
    "    MUL TEMP[15].x, TEMP[15].xxxx, TEMP[5].yyyy\n" \
    "    MIN TEMP[15].x, TEMP[15].xxxx, IMM[3].yyyy\n" \
    /* Diff = alb * kd * (1/pi) * NdotL */ \
    "    MUL TEMP[15].y, TEMP[12].zzzz, IMM[3].zzzz\n" \
    "    MUL TEMP[16].xyz, TEMP[2], TEMP[4].xxxx\n" \
    "    MUL TEMP[16].xyz, TEMP[16], TEMP[15].yyyy\n" \
    "    MUL TEMP[17].xyz, TEMP[3], TEMP[15].xxxx\n" \
    "    MUL TEMP[17].xyz, TEMP[17], TEMP[12].zzzz\n" \
    "    ADD TEMP[16].xyz, TEMP[16], TEMP[17]\n" \
    /* Tight dielectric clearcoat specular catchlight */ \
    "    SGT TEMP[18].x, TEMP[6].xxxx, IMM[6].xxxx\n" \
    "    IF TEMP[18].xxxx\n" \
    "      POW TEMP[18].y, TEMP[14].xxxx, IMM[6].zzzz\n" \
    "      MUL TEMP[18].y, TEMP[18].yyyy, IMM[6].wwww\n" \
    "      MUL TEMP[18].y, TEMP[18].yyyy, TEMP[6].xxxx\n" \
    "      MUL TEMP[18].y, TEMP[18].yyyy, TEMP[12].zzzz\n" \
    "      ADD TEMP[16].xyz, TEMP[16], TEMP[18].yyyy\n" \
    "    ENDIF\n" \
    "    MUL TEMP[17].xyz, CONST[" #crgb "], TEMP[12].yyyy\n" \
    "    MUL TEMP[17].xyz, TEMP[17], TEMP[6].wwww\n" \
    "    MAD TEMP[9].xyz, TEMP[16], TEMP[17], TEMP[9]\n" \
    "  ENDIF\n" \
    "ENDIF\n"

#define PBR_PCF_TAP(ox_tok, oy_tok) \
    "MAD TEMP[12].xy, CONST[22].yyyy, " ox_tok ", TEMP[8].xyxy\n" \
    "ADD TEMP[12].y, TEMP[12].yyyy, " oy_tok "\n" \
    "TEX TEMP[13], TEMP[12], SAMP[1], 2D\n" \
    "SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n" \
    "ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"

static const char *const k_tgsi_fs_pbr3d =
    "FRAG\n"
    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
    "DCL IN[0], COLOR, COLOR\n"
    "DCL IN[1], GENERIC[0], PERSPECTIVE\n"
    "DCL IN[2], GENERIC[1], PERSPECTIVE\n"
    "DCL IN[3], GENERIC[2], PERSPECTIVE\n"
    "DCL IN[4], GENERIC[3], PERSPECTIVE\n"
    "DCL CONST[0..22]\n"
    "DCL SAMP[0]\n"
    "DCL SAMP[1]\n"
    "DCL SAMP[2]\n"
    "DCL SAMP[3]\n"
    "DCL SVIEW[0], 2D, FLOAT\n"
    "DCL SVIEW[1], 2D, FLOAT\n"
    "DCL SVIEW[2], 2D, FLOAT\n"
    "DCL SVIEW[3], 2D, FLOAT\n"
    "DCL OUT[0], COLOR\n"
    "DCL TEMP[0..19]\n"
    "IMM FLT32 { 0.0, 1.0, 0.5, 0.04 }\n"
    "IMM FLT32 { 0.02, 0.00001, 5.0, 0.125 }\n"
    "IMM FLT32 { 0.25, 4.0, 0.14, 0.02 }\n"
    "IMM FLT32 { 3.14159265, 8.0, 0.31830988, 0.5 }\n"
    "IMM FLT32 { 1.5, 2.5, 3.5, 4.5 }\n"
    "IMM FLT32 { 5.5, 6.5, 7.5, 0.9 }\n"
    "IMM FLT32 { 0.002, 0.998, 160.0, 0.85 }\n"
    "IMM FLT32 { -1.0, 0.2, 2.2, 0.05 }\n"
    "IMM FLT32 { 1.35, 0.03, 18.0, 0.08 }\n"
    /* TEMP[0] = N (normalized world normal), TEMP[1] = V (normalized view) */
    "DP3 TEMP[7].x, IN[3], IN[3]\n"
    "MAX TEMP[7].x, TEMP[7].xxxx, IMM[1].yyyy\n"
    "RSQ TEMP[7].x, TEMP[7].xxxx\n"
    "MUL TEMP[0].xyz, IN[3], TEMP[7].xxxx\n"
    "SUB TEMP[1].xyz, CONST[0], IN[2]\n"
    "DP3 TEMP[7].x, TEMP[1], TEMP[1]\n"
    "MAX TEMP[7].x, TEMP[7].xxxx, IMM[1].yyyy\n"
    "RSQ TEMP[7].x, TEMP[7].xxxx\n"
    "MUL TEMP[1].xyz, TEMP[1], TEMP[7].xxxx\n"
    /* TEMP[2] = albedo = CONST[2] * IN[0] * (tex ? TEX(SAMP[0]) : 1) */
    "MUL TEMP[2].xyz, CONST[2], IN[0]\n"
    "MOV TEMP[2].w, IN[0].wwww\n"
    "SGT TEMP[7].x, CONST[2].wwww, IMM[0].zzzz\n"
    "IF TEMP[7].xxxx\n"
    "  TEX TEMP[8], IN[1], SAMP[0], 2D\n"
    "  MUL TEMP[2], TEMP[2], TEMP[8]\n"
    "ENDIF\n"
    /* Effective roughness in TEMP[5].w (with subtle radial brushed micro-variation if enabled) */
    "MAX TEMP[5].w, CONST[1].yyyy, IMM[1].xxxx\n"
    "SGT TEMP[7].x, CONST[22].zzzz, IMM[0].zzzz\n"
    "IF TEMP[7].xxxx\n"
    "  MUL TEMP[7].y, IN[2].xxxx, IN[2].xxxx\n"
    "  MAD TEMP[7].y, IN[2].zzzz, IN[2].zzzz, TEMP[7].yyyy\n"
    "  RSQ TEMP[7].z, TEMP[7].yyyy\n"
    "  MUL TEMP[7].y, TEMP[7].yyyy, TEMP[7].zzzz\n"
    "  MUL TEMP[7].y, TEMP[7].yyyy, IMM[8].zzzz\n"
    "  FRC TEMP[7].y, TEMP[7].yyyy\n"
    "  SUB TEMP[7].y, TEMP[7].yyyy, IMM[0].zzzz\n"
    "  ABS TEMP[7].y, TEMP[7].yyyy\n"
    "  SUB TEMP[7].y, TEMP[7].yyyy, IMM[2].xxxx\n"
    "  MAD TEMP[5].w, TEMP[7].yyyy, IMM[8].wwww, TEMP[5].wwww\n"
    "  MAX TEMP[5].w, TEMP[5].wwww, IMM[1].xxxx\n"
    "ENDIF\n"
    "MIN TEMP[5].w, TEMP[5].wwww, IMM[0].yyyy\n"
    /* TEMP[4].x = kd = 1 - metallic; TEMP[4].y = a2 = a^2; TEMP[4].z = k; TEMP[4].w = 1 - k */
    "SUB TEMP[4].x, IMM[0].yyyy, CONST[1].xxxx\n"
    "MUL TEMP[7].z, TEMP[5].wwww, TEMP[5].wwww\n" /* alpha = r^2 */
    "MUL TEMP[4].y, TEMP[7].zzzz, TEMP[7].zzzz\n" /* a2 = alpha^2 */
    "MAX TEMP[4].y, TEMP[4].yyyy, IMM[1].yyyy\n"
    "ADD TEMP[7].w, TEMP[5].wwww, IMM[0].yyyy\n"
    "MUL TEMP[7].w, TEMP[7].wwww, TEMP[7].wwww\n"
    "MUL TEMP[4].z, TEMP[7].wwww, IMM[1].wwww\n" /* k = (r+1)^2 / 8 */
    "SUB TEMP[4].w, IMM[0].yyyy, TEMP[4].zzzz\n"
    /* NdotV in TEMP[5].z, Gv in TEMP[5].x, denom=1/(4*NdotV) in TEMP[5].y */
    "DP3 TEMP[5].z, TEMP[0], TEMP[1]\n"
    "MAX TEMP[5].z, TEMP[5].zzzz, IMM[0].xxxx\n"
    "MIN TEMP[5].z, TEMP[5].zzzz, IMM[0].yyyy\n"
    "MAD TEMP[7].x, TEMP[5].zzzz, TEMP[4].wwww, TEMP[4].zzzz\n"
    "MAX TEMP[7].x, TEMP[7].xxxx, IMM[1].yyyy\n"
    "RCP TEMP[7].y, TEMP[7].xxxx\n"
    "MUL TEMP[5].x, TEMP[5].zzzz, TEMP[7].yyyy\n" /* Gv */
    "MAX TEMP[7].z, TEMP[5].zzzz, IMM[1].xxxx\n"
    "MUL TEMP[7].z, TEMP[7].zzzz, IMM[2].yyyy\n" /* 4*NdotV */
    "RCP TEMP[5].y, TEMP[7].zzzz\n"
    /* F0 = mix(0.04, albedo, metallic); TEMP[3] = F = F0 + (1 - F0)*(1 - NdotV)^5 */
    "LRP TEMP[7].xyz, CONST[1].xxxx, TEMP[2], IMM[0].wwww\n"
    "SUB TEMP[7].w, IMM[0].yyyy, TEMP[5].zzzz\n"
    "MAX TEMP[7].w, TEMP[7].wwww, IMM[0].xxxx\n"
    "MUL TEMP[8].x, TEMP[7].wwww, TEMP[7].wwww\n"
    "MUL TEMP[8].x, TEMP[8].xxxx, TEMP[8].xxxx\n"
    "MUL TEMP[7].w, TEMP[8].xxxx, TEMP[7].wwww\n" /* fresnel pow5 without POW */
    "SUB TEMP[8].xyz, IMM[0].yyyy, TEMP[7]\n"
    "MAD TEMP[3].xyz, TEMP[8], TEMP[7].wwww, TEMP[7]\n"
    /* Specular AO in TEMP[6].y, Clearcoat Fresnel F_cc in TEMP[6].x */
    "MOV TEMP[8].x, CONST[1].wwww\n" /* eff_ao (material/global AO, independent of vertex albedo red) */
    "ADD TEMP[8].y, TEMP[5].zzzz, TEMP[8].xxxx\n"
    "MUL TEMP[8].y, TEMP[8].yyyy, TEMP[8].yyyy\n"
    "SUB TEMP[8].y, TEMP[8].yyyy, IMM[0].yyyy\n"
    "ADD TEMP[6].y, TEMP[8].yyyy, TEMP[8].xxxx\n"
    "MAX TEMP[6].y, TEMP[6].yyyy, IMM[7].wwww\n"
    "MIN TEMP[6].y, TEMP[6].yyyy, IMM[0].yyyy\n"
    "SUB TEMP[8].z, IMM[0].yyyy, IMM[0].wwww\n"
    "MAD TEMP[6].x, TEMP[8].zzzz, TEMP[7].wwww, IMM[0].wwww\n" /* F_schlick(0.04) */
    "MUL TEMP[6].x, TEMP[6].xxxx, CONST[1].zzzz\n"
    "MUL TEMP[6].x, TEMP[6].xxxx, TEMP[6].yyyy\n"
    /* Energy conservation under clearcoat */
    "MUL TEMP[8].z, TEMP[6].xxxx, IMM[0].zzzz\n"
    "SUB TEMP[8].z, IMM[0].yyyy, TEMP[8].zzzz\n"
    "MUL TEMP[4].x, TEMP[4].xxxx, TEMP[8].zzzz\n"
    /* Soft PCF shadow factor in TEMP[6].w */
    "MOV TEMP[6].w, IMM[0].yyyy\n"
    "SGT TEMP[7].x, CONST[3].wwww, IMM[0].zzzz\n"
    "IF TEMP[7].xxxx\n"
    "  RCP TEMP[7].y, IN[4].wwww\n"
    "  MUL TEMP[8].xyz, IN[4], TEMP[7].yyyy\n"
    "  MAD TEMP[8].x, TEMP[8].xxxx, IMM[0].zzzz, IMM[0].zzzz\n"
    "  MUL TEMP[7].w, TEMP[8].yyyy, IMM[0].zzzz\n"
    "  SUB TEMP[8].y, IMM[0].zzzz, TEMP[7].wwww\n"
    "  MAD TEMP[8].z, TEMP[8].zzzz, IMM[0].zzzz, IMM[0].zzzz\n"
    /* Slope-scaled bias using normalized Light 0 direction */
    "  DP3 TEMP[10].x, CONST[6], CONST[6]\n"
    "  MAX TEMP[10].x, TEMP[10].xxxx, IMM[1].yyyy\n"
    "  RSQ TEMP[10].x, TEMP[10].xxxx\n"
    "  MUL TEMP[11].xyz, CONST[6], TEMP[10].xxxx\n"
    "  DP3 TEMP[10].y, TEMP[0], TEMP[11]\n"
    "  MAX TEMP[10].y, TEMP[10].yyyy, IMM[0].xxxx\n"
    "  MIN TEMP[10].y, TEMP[10].yyyy, IMM[0].yyyy\n"
    "  SUB TEMP[10].y, IMM[0].yyyy, TEMP[10].yyyy\n"
    "  MAD TEMP[10].x, TEMP[10].yyyy, IMM[7].zzzz, IMM[0].yyyy\n"
    "  MUL TEMP[10].x, CONST[5].wwww, TEMP[10].xxxx\n"
    "  SUB TEMP[10].z, TEMP[8].zzzz, TEMP[10].xxxx\n"
    "  MAX TEMP[12].w, CONST[22].wwww, IMM[8].yyyy\n" /* shadow_floor */
    "  SGT TEMP[10].y, CONST[22].yyyy, IMM[1].yyyy\n"
    "  IF TEMP[10].yyyy\n"
    "    MOV TEMP[11].w, IMM[0].xxxx\n"
    "    MUL TEMP[14].x, CONST[22].yyyy, IMM[7].xxxx\n" /* -t */
    "    TEX TEMP[13], TEMP[8], SAMP[1], 2D\n" /* (0, 0) */
    "    SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n"
    "    ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"
    "    ADD TEMP[12].x, TEMP[8].xxxx, CONST[22].yyyy\n"
    "    ADD TEMP[12].y, TEMP[8].yyyy, CONST[22].yyyy\n"
    "    TEX TEMP[13], TEMP[12], SAMP[1], 2D\n" /* (+t, +t) */
    "    SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n"
    "    ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"
    "    ADD TEMP[12].x, TEMP[8].xxxx, TEMP[14].xxxx\n"
    "    TEX TEMP[13], TEMP[12], SAMP[1], 2D\n" /* (-t, +t) */
    "    SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n"
    "    ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"
    "    ADD TEMP[12].y, TEMP[8].yyyy, TEMP[14].xxxx\n"
    "    TEX TEMP[13], TEMP[12], SAMP[1], 2D\n" /* (-t, -t) */
    "    SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n"
    "    ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"
    "    ADD TEMP[12].x, TEMP[8].xxxx, CONST[22].yyyy\n"
    "    TEX TEMP[13], TEMP[12], SAMP[1], 2D\n" /* (+t, -t) */
    "    SGE TEMP[13].x, TEMP[13].xxxx, TEMP[10].zzzz\n"
    "    ADD TEMP[11].w, TEMP[11].wwww, TEMP[13].xxxx\n"
    "    MUL TEMP[11].w, TEMP[11].wwww, IMM[7].yyyy\n"
    "    LRP TEMP[6].w, TEMP[11].wwww, IMM[0].yyyy, TEMP[12].wwww\n"
    "  ELSE\n"
    "    TEX TEMP[9], TEMP[8], SAMP[1], 2D\n"
    "    SGE TEMP[10].y, TEMP[10].zzzz, TEMP[9].xxxx\n"
    "    IF TEMP[10].yyyy\n"
    "      MOV TEMP[6].w, IMM[2].xxxx\n"
    "    ENDIF\n"
    "  ENDIF\n"
    "ENDIF\n"
    /* Ambient hemisphere + emissive + studio environment reflection in TEMP[9] */
    "MAD TEMP[7].x, TEMP[0].yyyy, IMM[0].zzzz, IMM[0].zzzz\n"
    "LRP TEMP[8].xyz, TEMP[7].xxxx, CONST[4], CONST[5]\n"
    "MUL TEMP[8].xyz, TEMP[8], TEMP[2]\n"
    "MUL TEMP[8].xyz, TEMP[8], TEMP[4].xxxx\n"
    "MUL TEMP[8].xyz, TEMP[8], CONST[1].wwww\n"
    "ADD TEMP[9].xyz, CONST[3], TEMP[8]\n"
    /* Environment reflection (Dual Octahedral HDRI if CONST[22].x > 0.5, else sky/ground gradient) */
    "SGT TEMP[7].x, CONST[0].wwww, IMM[1].yyyy\n"
    "IF TEMP[7].xxxx\n"
    "  DP3 TEMP[7].y, TEMP[0], TEMP[1]\n"
    "  ADD TEMP[7].y, TEMP[7].yyyy, TEMP[7].yyyy\n"
    "  MUL TEMP[8].xyz, TEMP[0], TEMP[7].yyyy\n"
    "  SUB TEMP[8].xyz, TEMP[8], TEMP[1]\n" /* R = 2*(N.V)*N - V */
    "  SGT TEMP[10].x, CONST[22].xxxx, IMM[0].zzzz\n"
    "  IF TEMP[10].xxxx\n"
    "    ABS TEMP[10].xyz, TEMP[8]\n"
    "    ADD TEMP[10].w, TEMP[10].xxxx, TEMP[10].yyyy\n"
    "    ADD TEMP[10].w, TEMP[10].wwww, TEMP[10].zzzz\n"
    "    MAX TEMP[10].w, TEMP[10].wwww, IMM[1].yyyy\n"
    "    RCP TEMP[10].w, TEMP[10].wwww\n"
    "    MUL TEMP[11].x, TEMP[8].xxxx, TEMP[10].wwww\n"
    "    MUL TEMP[11].y, TEMP[8].zzzz, TEMP[10].wwww\n"
    "    SGT TEMP[10].z, IMM[0].xxxx, TEMP[8].yyyy\n"
    "    IF TEMP[10].zzzz\n"
    "      ABS TEMP[12].xy, TEMP[11]\n"
    "      SUB TEMP[12].x, IMM[0].yyyy, TEMP[12].yyyy\n"
    "      ABS TEMP[12].z, TEMP[11].xxxx\n"
    "      SUB TEMP[12].y, IMM[0].yyyy, TEMP[12].zzzz\n"
    "      SGT TEMP[10].z, IMM[0].xxxx, TEMP[11].xxxx\n"
    "      IF TEMP[10].zzzz\n"
    "        MUL TEMP[12].x, TEMP[12].xxxx, IMM[7].xxxx\n"
    "      ENDIF\n"
    "      SGT TEMP[10].z, IMM[0].xxxx, TEMP[11].yyyy\n"
    "      IF TEMP[10].zzzz\n"
    "        MUL TEMP[12].y, TEMP[12].yyyy, IMM[7].xxxx\n"
    "      ENDIF\n"
    "      MOV TEMP[11].xy, TEMP[12]\n"
    "    ENDIF\n"
    "    MAD TEMP[11].xy, TEMP[11], IMM[0].zzzz, IMM[0].zzzz\n"
    "    MAX TEMP[11].xy, TEMP[11], IMM[6].xxxx\n"
    "    MIN TEMP[11].xy, TEMP[11], IMM[6].yyyy\n"
    "    TEX TEMP[12], TEMP[11], SAMP[2], 2D\n"
    "    TEX TEMP[13], TEMP[11], SAMP[3], 2D\n"
    "    MUL TEMP[10].z, TEMP[5].wwww, IMM[8].xxxx\n"
    "    MIN TEMP[10].z, TEMP[10].zzzz, IMM[0].yyyy\n"
    "    LRP TEMP[14].xyz, TEMP[10].zzzz, TEMP[13], TEMP[12]\n"
    "    MUL TEMP[14].xyz, TEMP[14], TEMP[3]\n"
    "    MUL TEMP[14].xyz, TEMP[14], CONST[0].wwww\n"
    "    MAD TEMP[9].xyz, TEMP[14], TEMP[6].yyyy, TEMP[9]\n"
    /* Dedicated glossy clearcoat mirror reflection on SAMP[2] */
    "    SGT TEMP[10].z, TEMP[6].xxxx, IMM[6].xxxx\n"
    "    IF TEMP[10].zzzz\n"
    "      MUL TEMP[14].xyz, TEMP[12], TEMP[6].xxxx\n"
    "      MAD TEMP[9].xyz, TEMP[14], CONST[0].wwww, TEMP[9]\n"
    "    ENDIF\n"
    "  ELSE\n"
    "    MAD TEMP[7].z, TEMP[8].yyyy, IMM[0].zzzz, IMM[0].zzzz\n"
    "    LRP TEMP[10].xyz, TEMP[7].zzzz, CONST[4], CONST[5]\n"
    "    MUL TEMP[10].xyz, TEMP[10], TEMP[3]\n"
    "    MUL TEMP[10].xyz, TEMP[10], CONST[0].wwww\n"
    "    MAD TEMP[9].xyz, TEMP[10], TEMP[6].yyyy, TEMP[9]\n"
    "  ENDIF\n"
    "ENDIF\n"
    /* Light accumulation (light 0 uses shadow attenuation TEMP[6].w, others use 1.0) */
    PBR_LIGHT_BLOCK(6,  7,  "IMM[0].zzzz")
    "MOV TEMP[6].w, IMM[0].yyyy\n"
    PBR_LIGHT_BLOCK(8,  9,  "IMM[4].xxxx")
    PBR_LIGHT_BLOCK(10, 11, "IMM[4].yyyy")
    PBR_LIGHT_BLOCK(12, 13, "IMM[4].zzzz")
    PBR_LIGHT_BLOCK(14, 15, "IMM[4].wwww")
    PBR_LIGHT_BLOCK(16, 17, "IMM[5].xxxx")
    PBR_LIGHT_BLOCK(18, 19, "IMM[5].yyyy")
    PBR_LIGHT_BLOCK(20, 21, "IMM[5].zzzz")
    "SGT TEMP[10].x, CONST[7].wwww, IMM[1].yyyy\n"
    "IF TEMP[10].xxxx\n"
    "  MUL TEMP[9].w, TEMP[2].wwww, CONST[7].wwww\n"
    "ELSE\n"
    "  MOV TEMP[9].w, TEMP[2].wwww\n"
    "ENDIF\n"
    "MOV OUT[0], TEMP[9]\n"
    "END\n";

#undef PBR_PCF_TAP

#undef STD3D_LIGHT_BLOCK
#undef PBR_LIGHT_BLOCK

#endif /* IPO_VIRTIO_GPU_SHADERS_H */
