// Rawr 17U fork: OpenDRT v1.1.0 (Jed Smith, https://github.com/jedypod/open-display-transform), the HDR display
// rendering of the "HDR HLG OpenDRT" and "HDR PQ OpenDRT" video profiles (TransferFunction::HlgOpenDrt/PqOpenDrt).
// License: GNU General Public License v3.0, as the original (OpenDRT.dctl); this file is a derivative of it. Ported
// to GLSL from Klipp's Kotlin port (Flabbjaxaren/klipp, engine/OpenDrt.kt, with the HLG output of Klipp Lab): the
// "Standard" look and tonescale, D65 creative white, 1000 cd/m2 peak, dark surround (the original's Rec.2100 display
// presets). Mid grey: 25 cd/m2 (OpenDRT's default is 10; Klipp's grey control goes up to 25) so that, with OpenDRT's
// grey boost, scene 18% lands on about 36 cd/m2 (where the plain HLG/PQ curves put it) and scene diffuse white on about
// 275 cd/m2 (odrt1: 18 cd/m2 looked a little dark on the phone). Input: scene-linear
// Rec.2020; output: HLG (BT.2100, 1000 cd/m2, system gamma 1.2) or PQ (ST 2084) code values in Rec.2020.

// Tonescale constants for peak 1000 cd/m2, grey 25 cd/m2, grey boost 0.13, surround 0 (computed as in OpenDRT).
const float ODRT_TS_P = 1.66;
const float ODRT_TS_S = 1.1852451488205171;
const float ODRT_TS_S1 = 0.7133428373123935;
const float ODRT_TS_SLP100 = 0.2414405258042697;
const float ODRT_TS_M2 = 10.023342993908397;
const float ODRT_TN_TOE = 0.003;
const float ODRT_TN_OFF = 0.005;
// "Standard" look.
const float ODRT_RS_SA = 0.35, ODRT_RS_RW = 0.25, ODRT_RS_BW = 0.55;
const float ODRT_PT_LML = 0.25, ODRT_PT_LML_R = 0.5, ODRT_PT_LML_G = 0.0, ODRT_PT_LML_B = 0.1;
const float ODRT_PT_LMH = 0.25, ODRT_PT_LMH_R = 0.5, ODRT_PT_LMH_B = 0.0;
const float ODRT_PTL_C = 0.06, ODRT_PTL_M = 0.08, ODRT_PTL_Y = 0.06;
const float ODRT_PTM_LOW = 0.4, ODRT_PTM_LOW_RNG = 0.25, ODRT_PTM_LOW_ST = 0.5;
const float ODRT_PTM_HIGH = -0.8, ODRT_PTM_HIGH_RNG = 0.35, ODRT_PTM_HIGH_ST = 0.4;
const float ODRT_BRL = 0.0, ODRT_BRL_R = -2.5, ODRT_BRL_G = -1.5, ODRT_BRL_B = -1.5, ODRT_BRL_RNG = 0.5, ODRT_BRL_ST = 0.35;
const float ODRT_BRLP = -0.5, ODRT_BRLP_R = -1.25, ODRT_BRLP_G = -1.25, ODRT_BRLP_B = -0.25;
const float ODRT_HC_R = 1.0, ODRT_HC_R_RNG = 0.3;
const float ODRT_HS_R = 0.6, ODRT_HS_R_RNG = 0.6, ODRT_HS_G = 0.35, ODRT_HS_G_RNG = 1.0, ODRT_HS_B = 0.66, ODRT_HS_B_RNG = 1.0;
const float ODRT_HS_C = 0.25, ODRT_HS_C_RNG = 1.0, ODRT_HS_M = 0.0, ODRT_HS_M_RNG = 1.0, ODRT_HS_Y = 0.0, ODRT_HS_Y_RNG = 1.0;
const float ODRT_PI = 3.14159265358979;

// OpenDRT's matrices, written row-major as in the original: GLSL fills columns, so they apply as v * M.
const mat3 ODRT_REC2020_TO_XYZ = mat3(
    0.636958048301290991, 0.144616903586208406, 0.168880975164172054,
    0.26270021201126692, 0.677998071518871148, 0.0593017164698619384,
    0.0, 0.0280726930490874452, 1.06098505771079066);
const mat3 ODRT_XYZ_TO_P3D65 = mat3(
    2.49349691194142542, -0.93138361791912383, -0.402710784450716841,
    -0.829488969561574696, 1.76266406031834655, 0.0236246858419435941,
    0.0358458302437844531, -0.0761723892680418041, 0.956884524007687309);
const mat3 ODRT_P3_TO_REC2020 = mat3(
    0.753833034361722221, 0.198597369052616435, 0.0475695965856618441,
    0.0457438489653582137, 0.9417772198116936, 0.0124789312229481135,
    -0.0012103403545183941, 0.0176017173010899926, 0.983608623053428777);

float odrtSpow(float a, float b) { return a <= 0.0 ? a : pow(a, b); }
float odrtToeQuadratic(float x, float toe) { return odrtSpow(x, 2.0) / (x + toe); }
float odrtToeQuadraticInv(float x, float toe) { return (x + sqrt(max(x * (4.0 * toe + x), 0.0))) * 0.5; }
float odrtHyperbolic(float x, float s, float p) { return odrtSpow(x / (x + s), p); }
float odrtSoftplus(float x, float s) {
    if (x > 10.0 * s || s < 1.0e-4) return x;
    return s * log(max(0.0, 1.0 + exp(x / s)));
}
float odrtGauss(float x, float w) { return exp(-x * x / w); }
// The original's fmod (truncating, the dividend's sign), not GLSL's mod.
float odrtFmod(float a, float b) { return a - b * trunc(a / b); }
float odrtHueOffset(float h, float o) { return odrtFmod(h - o + ODRT_PI, 2.0 * ODRT_PI) - ODRT_PI; }

// Scene-linear Rec.2020 -> display-linear Rec.2020, 1.0 = 1000 cd/m2 (the original's HDR path before its EOTF).
vec3 rawrOpenDrtDisplay(vec3 scene) {
    vec3 rgb = (scene * ODRT_REC2020_TO_XYZ) * ODRT_XYZ_TO_P3D65;

    // Rendering space.
    const vec3 rsW = vec3(ODRT_RS_RW, 1.0 - ODRT_RS_RW - ODRT_RS_BW, ODRT_RS_BW);
    float satL = dot(rgb, rsW);
    rgb = satL * ODRT_RS_SA + rgb * (1.0 - ODRT_RS_SA) + ODRT_TN_OFF;

    float tsn = sqrt(max(0.0, dot(rgb, rgb))) / 1.7320508;
    rgb = tsn == 0.0 ? vec3(0.0) : rgb / tsn;

    float oppX = rgb.r - rgb.b;
    float oppY = rgb.g - (rgb.r + rgb.b) * 0.5;
    float achD = sqrt(max(0.0, oppX * oppX + oppY * oppY)) * 0.5;
    achD = 1.25 * odrtToeQuadratic(achD, 0.25);
    float hue = (oppX == 0.0 && oppY == 0.0) ? 0.0 : atan(oppX, oppY);
    hue = odrtFmod(hue + ODRT_PI + 1.10714931, 2.0 * ODRT_PI);

    float haR = odrtGauss(odrtHueOffset(hue, 0.1), 0.66);
    float haG = odrtGauss(odrtHueOffset(hue, 4.3), 0.66);
    float haB = odrtGauss(odrtHueOffset(hue, 2.3), 0.66);
    float hsR = odrtGauss(odrtHueOffset(hue, -0.4), 0.66);
    float hsG = haG;
    float hsB = odrtGauss(odrtHueOffset(hue, 2.5), 0.66);
    float cmyC = odrtGauss(odrtHueOffset(hue, 3.3), 0.5);
    float cmyM = odrtGauss(odrtHueOffset(hue, 1.3), 0.5);
    float cmyY = odrtGauss(odrtHueOffset(hue, -1.15), 0.5);

    // Brilliance.
    {
        float tsf = pow(max(tsn / (tsn + 1.0), 0.0), 1.0 - ODRT_BRL_RNG);
        float exf = (ODRT_BRL + ODRT_BRL_R * haR + ODRT_BRL_G * haG + ODRT_BRL_B * haB) * pow(max(achD, 0.0), 1.0 / ODRT_BRL_ST);
        tsn *= exp2(exf * (exf < 0.0 ? tsf : 1.0 - tsf));
    }

    float tsnPt = odrtHyperbolic(tsn, ODRT_TS_S1, ODRT_TS_P);
    float tsnConst = odrtHyperbolic(tsn, ODRT_TS_SLP100, ODRT_TS_P);
    tsn = odrtHyperbolic(tsn, ODRT_TS_S, ODRT_TS_P);

    // Hue contrast (red).
    {
        float hcTs = 1.0 - tsnConst;
        float hcC = hcTs * (1.0 - achD) + achD * (1.0 - hcTs);
        hcC *= achD * haR;
        hcTs = pow(max(hcTs, 0.0), 1.0 / ODRT_HC_R_RNG);
        float hcF = ODRT_HC_R * (hcC - 2.0 * hcC * hcTs) + 1.0;
        rgb.g *= hcF;
        rgb.b *= hcF;
    }
    // Hue shift RGB.
    {
        float x = hsR * achD * pow(max(tsnPt, 0.0), 1.0 / ODRT_HS_R_RNG) * ODRT_HS_R;
        float y = hsG * achD * pow(max(tsnPt, 0.0), 1.0 / ODRT_HS_G_RNG) * -ODRT_HS_G;
        float z = hsB * achD * pow(max(tsnPt, 0.0), 1.0 / ODRT_HS_B_RNG) * -ODRT_HS_B;
        rgb += vec3(z - y, x - z, y - x);
    }
    // Hue shift CMY.
    {
        float c = max(1.0 - tsnPt, 0.0);
        float x = cmyC * achD * pow(c, 1.0 / ODRT_HS_C_RNG) * -ODRT_HS_C;
        float y = cmyM * achD * pow(c, 1.0 / ODRT_HS_M_RNG) * ODRT_HS_M;
        float z = cmyY * achD * pow(c, 1.0 / ODRT_HS_Y_RNG) * ODRT_HS_Y;
        rgb += vec3(z - y, x - z, y - x);
    }

    // Purity compression.
    float ptLmlP = 1.0 + 4.0 * (1.0 - tsnPt) * (ODRT_PT_LML + ODRT_PT_LML_R * hsR + ODRT_PT_LML_G * hsG + ODRT_PT_LML_B * hsB);
    float ptf = 1.0 - pow(max(tsnPt, 0.0), ptLmlP);
    float ptLmhP = (1.0 - achD * (ODRT_PT_LMH_R * hsR + ODRT_PT_LMH_B * hsB)) * (1.0 - ODRT_PT_LMH * achD);
    ptf = pow(max(ptf, 0.0), ptLmhP);
    {
        float low = 1.0 + ODRT_PTM_LOW * exp(-2.0 * achD * achD / ODRT_PTM_LOW_ST) *
                              pow(max(1.0 - tsnConst, 0.0), 1.0 / ODRT_PTM_LOW_RNG);
        float high = 1.0 + ODRT_PTM_HIGH * exp(-2.0 * achD * achD / ODRT_PTM_HIGH_ST) *
                               pow(max(tsnPt, 0.0), 1.0 / (4.0 * ODRT_PTM_HIGH_RNG));
        ptf *= low * high;
    }
    rgb = rgb * ptf + 1.0 - ptf;

    // Back from the rendering space. (The creative white is D65, the display's: no adaptation.)
    satL = dot(rgb, rsW);
    rgb = (satL * ODRT_RS_SA - rgb) / (ODRT_RS_SA - 1.0);

    // Brilliance (post).
    {
        float bx = rgb.r - rgb.b;
        float by = rgb.g - (rgb.r + rgb.b) * 0.5;
        float bAch = sqrt(max(0.0, bx * bx + by * by)) * 0.25;
        bAch = 1.1 * (bAch * bAch / (bAch + 0.1));
        float m = ODRT_BRLP + ODRT_BRLP_R * achD * haR + ODRT_BRLP_G * achD * haG + ODRT_BRLP_B * achD * haB;
        rgb *= exp2(m * bAch * tsn);
    }
    // Purity compression (low).
    rgb = vec3(odrtSoftplus(rgb.r, ODRT_PTL_C), odrtSoftplus(rgb.g, ODRT_PTL_M), odrtSoftplus(rgb.b, ODRT_PTL_Y));

    tsn *= ODRT_TS_M2;
    tsn = odrtToeQuadratic(tsn, ODRT_TN_TOE);
    tsn *= 0.1;  // display scale: 1.0 = 1000 cd/m2
    rgb = max(rgb * tsn, vec3(0.0));
    return clamp(rgb * ODRT_P3_TO_REC2020, 0.0, 1.0);
}

// HLG: the inverse of the BT.2100 HLG EOTF for a 1000 cd/m2 display (system gamma 1.2), as OpenDRT's eotf_hlg.
vec3 rawrOpenDrtHlg(vec3 scene) {
    vec3 d = rawrOpenDrtDisplay(scene);
    float yd = dot(vec3(0.2627, 0.6780, 0.0593), d);
    float k = yd > 0.0 ? pow(yd, (1.0 - 1.2) / 1.2) : 0.0;
    vec3 e = d * k;
    vec3 outv;
    for (int i = 0; i < 3; ++i)
        outv[i] = e[i] <= 1.0 / 12.0 ? sqrt(3.0 * max(e[i], 0.0)) : 0.17883277 * log(12.0 * e[i] - 0.28466892) + 0.55991073;
    return outv;
}

// PQ: ST 2084 of the display light (1.0 here = 1000 cd/m2 = 0.1 of PQ's 10000).
vec3 rawrOpenDrtPq(vec3 scene) {
    vec3 y = pow(rawrOpenDrtDisplay(scene) * 0.1, vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}
