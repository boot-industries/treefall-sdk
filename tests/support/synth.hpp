// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace orpheus::tests::support {

inline constexpr std::size_t kSineTableSize = 2048;
inline constexpr std::array<std::int32_t, kSineTableSize> kSineTable = {
    0,      101,    201,    302,    402,    503,    603,    704,    804,    905,    1005,   1106,
    1206,   1307,   1407,   1507,   1608,   1708,   1809,   1909,   2009,   2110,   2210,   2310,
    2410,   2511,   2611,   2711,   2811,   2911,   3012,   3112,   3212,   3312,   3412,   3512,
    3612,   3712,   3811,   3911,   4011,   4111,   4210,   4310,   4410,   4509,   4609,   4708,
    4808,   4907,   5007,   5106,   5205,   5305,   5404,   5503,   5602,   5701,   5800,   5899,
    5998,   6096,   6195,   6294,   6393,   6491,   6590,   6688,   6786,   6885,   6983,   7081,
    7179,   7277,   7375,   7473,   7571,   7669,   7767,   7864,   7962,   8059,   8157,   8254,
    8351,   8448,   8545,   8642,   8739,   8836,   8933,   9030,   9126,   9223,   9319,   9416,
    9512,   9608,   9704,   9800,   9896,   9992,   10087,  10183,  10278,  10374,  10469,  10564,
    10659,  10754,  10849,  10944,  11039,  11133,  11228,  11322,  11417,  11511,  11605,  11699,
    11793,  11886,  11980,  12074,  12167,  12260,  12353,  12446,  12539,  12632,  12725,  12817,
    12910,  13002,  13094,  13187,  13279,  13370,  13462,  13554,  13645,  13736,  13828,  13919,
    14010,  14101,  14191,  14282,  14372,  14462,  14553,  14643,  14732,  14822,  14912,  15001,
    15090,  15180,  15269,  15358,  15446,  15535,  15623,  15712,  15800,  15888,  15976,  16063,
    16151,  16238,  16325,  16413,  16499,  16586,  16673,  16759,  16846,  16932,  17018,  17104,
    17189,  17275,  17360,  17445,  17530,  17615,  17700,  17784,  17869,  17953,  18037,  18121,
    18204,  18288,  18371,  18454,  18537,  18620,  18703,  18785,  18868,  18950,  19032,  19113,
    19195,  19276,  19357,  19438,  19519,  19600,  19680,  19761,  19841,  19921,  20000,  20080,
    20159,  20238,  20317,  20396,  20475,  20553,  20631,  20709,  20787,  20865,  20942,  21019,
    21096,  21173,  21250,  21326,  21403,  21479,  21554,  21630,  21705,  21781,  21856,  21930,
    22005,  22079,  22154,  22227,  22301,  22375,  22448,  22521,  22594,  22667,  22739,  22812,
    22884,  22956,  23027,  23099,  23170,  23241,  23311,  23382,  23452,  23522,  23592,  23662,
    23731,  23801,  23870,  23938,  24007,  24075,  24143,  24211,  24279,  24346,  24413,  24480,
    24547,  24613,  24680,  24746,  24811,  24877,  24942,  25007,  25072,  25137,  25201,  25265,
    25329,  25393,  25456,  25519,  25582,  25645,  25708,  25770,  25832,  25893,  25955,  26016,
    26077,  26138,  26198,  26259,  26319,  26378,  26438,  26497,  26556,  26615,  26674,  26732,
    26790,  26848,  26905,  26962,  27019,  27076,  27133,  27189,  27245,  27300,  27356,  27411,
    27466,  27521,  27575,  27629,  27683,  27737,  27790,  27843,  27896,  27949,  28001,  28053,
    28105,  28157,  28208,  28259,  28310,  28360,  28411,  28460,  28510,  28560,  28609,  28658,
    28706,  28755,  28803,  28850,  28898,  28945,  28992,  29039,  29085,  29131,  29177,  29223,
    29268,  29313,  29358,  29403,  29447,  29491,  29534,  29578,  29621,  29664,  29706,  29749,
    29791,  29832,  29874,  29915,  29956,  29997,  30037,  30077,  30117,  30156,  30195,  30234,
    30273,  30311,  30349,  30387,  30424,  30462,  30498,  30535,  30571,  30607,  30643,  30679,
    30714,  30749,  30783,  30818,  30852,  30885,  30919,  30952,  30985,  31017,  31050,  31082,
    31113,  31145,  31176,  31206,  31237,  31267,  31297,  31327,  31356,  31385,  31414,  31442,
    31470,  31498,  31526,  31553,  31580,  31607,  31633,  31659,  31685,  31710,  31736,  31760,
    31785,  31809,  31833,  31857,  31880,  31903,  31926,  31949,  31971,  31993,  32014,  32036,
    32057,  32077,  32098,  32118,  32137,  32157,  32176,  32195,  32213,  32232,  32250,  32267,
    32285,  32302,  32318,  32335,  32351,  32367,  32382,  32397,  32412,  32427,  32441,  32455,
    32469,  32482,  32495,  32508,  32521,  32533,  32545,  32556,  32567,  32578,  32589,  32599,
    32609,  32619,  32628,  32637,  32646,  32655,  32663,  32671,  32678,  32685,  32692,  32699,
    32705,  32711,  32717,  32722,  32728,  32732,  32737,  32741,  32745,  32748,  32752,  32755,
    32757,  32759,  32761,  32763,  32765,  32766,  32766,  32767,  32767,  32767,  32766,  32766,
    32765,  32763,  32761,  32759,  32757,  32755,  32752,  32748,  32745,  32741,  32737,  32732,
    32728,  32722,  32717,  32711,  32705,  32699,  32692,  32685,  32678,  32671,  32663,  32655,
    32646,  32637,  32628,  32619,  32609,  32599,  32589,  32578,  32567,  32556,  32545,  32533,
    32521,  32508,  32495,  32482,  32469,  32455,  32441,  32427,  32412,  32397,  32382,  32367,
    32351,  32335,  32318,  32302,  32285,  32267,  32250,  32232,  32213,  32195,  32176,  32157,
    32137,  32118,  32098,  32077,  32057,  32036,  32014,  31993,  31971,  31949,  31926,  31903,
    31880,  31857,  31833,  31809,  31785,  31760,  31736,  31710,  31685,  31659,  31633,  31607,
    31580,  31553,  31526,  31498,  31470,  31442,  31414,  31385,  31356,  31327,  31297,  31267,
    31237,  31206,  31176,  31145,  31113,  31082,  31050,  31017,  30985,  30952,  30919,  30885,
    30852,  30818,  30783,  30749,  30714,  30679,  30643,  30607,  30571,  30535,  30498,  30462,
    30424,  30387,  30349,  30311,  30273,  30234,  30195,  30156,  30117,  30077,  30037,  29997,
    29956,  29915,  29874,  29832,  29791,  29749,  29706,  29664,  29621,  29578,  29534,  29491,
    29447,  29403,  29358,  29313,  29268,  29223,  29177,  29131,  29085,  29039,  28992,  28945,
    28898,  28850,  28803,  28755,  28706,  28658,  28609,  28560,  28510,  28460,  28411,  28360,
    28310,  28259,  28208,  28157,  28105,  28053,  28001,  27949,  27896,  27843,  27790,  27737,
    27683,  27629,  27575,  27521,  27466,  27411,  27356,  27300,  27245,  27189,  27133,  27076,
    27019,  26962,  26905,  26848,  26790,  26732,  26674,  26615,  26556,  26497,  26438,  26378,
    26319,  26259,  26198,  26138,  26077,  26016,  25955,  25893,  25832,  25770,  25708,  25645,
    25582,  25519,  25456,  25393,  25329,  25265,  25201,  25137,  25072,  25007,  24942,  24877,
    24811,  24746,  24680,  24613,  24547,  24480,  24413,  24346,  24279,  24211,  24143,  24075,
    24007,  23938,  23870,  23801,  23731,  23662,  23592,  23522,  23452,  23382,  23311,  23241,
    23170,  23099,  23027,  22956,  22884,  22812,  22739,  22667,  22594,  22521,  22448,  22375,
    22301,  22227,  22154,  22079,  22005,  21930,  21856,  21781,  21705,  21630,  21554,  21479,
    21403,  21326,  21250,  21173,  21096,  21019,  20942,  20865,  20787,  20709,  20631,  20553,
    20475,  20396,  20317,  20238,  20159,  20080,  20000,  19921,  19841,  19761,  19680,  19600,
    19519,  19438,  19357,  19276,  19195,  19113,  19032,  18950,  18868,  18785,  18703,  18620,
    18537,  18454,  18371,  18288,  18204,  18121,  18037,  17953,  17869,  17784,  17700,  17615,
    17530,  17445,  17360,  17275,  17189,  17104,  17018,  16932,  16846,  16759,  16673,  16586,
    16499,  16413,  16325,  16238,  16151,  16063,  15976,  15888,  15800,  15712,  15623,  15535,
    15446,  15358,  15269,  15180,  15090,  15001,  14912,  14822,  14732,  14643,  14553,  14462,
    14372,  14282,  14191,  14101,  14010,  13919,  13828,  13736,  13645,  13554,  13462,  13370,
    13279,  13187,  13094,  13002,  12910,  12817,  12725,  12632,  12539,  12446,  12353,  12260,
    12167,  12074,  11980,  11886,  11793,  11699,  11605,  11511,  11417,  11322,  11228,  11133,
    11039,  10944,  10849,  10754,  10659,  10564,  10469,  10374,  10278,  10183,  10087,  9992,
    9896,   9800,   9704,   9608,   9512,   9416,   9319,   9223,   9126,   9030,   8933,   8836,
    8739,   8642,   8545,   8448,   8351,   8254,   8157,   8059,   7962,   7864,   7767,   7669,
    7571,   7473,   7375,   7277,   7179,   7081,   6983,   6885,   6786,   6688,   6590,   6491,
    6393,   6294,   6195,   6096,   5998,   5899,   5800,   5701,   5602,   5503,   5404,   5305,
    5205,   5106,   5007,   4907,   4808,   4708,   4609,   4509,   4410,   4310,   4210,   4111,
    4011,   3911,   3811,   3712,   3612,   3512,   3412,   3312,   3212,   3112,   3012,   2911,
    2811,   2711,   2611,   2511,   2410,   2310,   2210,   2110,   2009,   1909,   1809,   1708,
    1608,   1507,   1407,   1307,   1206,   1106,   1005,   905,    804,    704,    603,    503,
    402,    302,    201,    101,    0,      -101,   -201,   -302,   -402,   -503,   -603,   -704,
    -804,   -905,   -1005,  -1106,  -1206,  -1307,  -1407,  -1507,  -1608,  -1708,  -1809,  -1909,
    -2009,  -2110,  -2210,  -2310,  -2410,  -2511,  -2611,  -2711,  -2811,  -2911,  -3012,  -3112,
    -3212,  -3312,  -3412,  -3512,  -3612,  -3712,  -3811,  -3911,  -4011,  -4111,  -4210,  -4310,
    -4410,  -4509,  -4609,  -4708,  -4808,  -4907,  -5007,  -5106,  -5205,  -5305,  -5404,  -5503,
    -5602,  -5701,  -5800,  -5899,  -5998,  -6096,  -6195,  -6294,  -6393,  -6491,  -6590,  -6688,
    -6786,  -6885,  -6983,  -7081,  -7179,  -7277,  -7375,  -7473,  -7571,  -7669,  -7767,  -7864,
    -7962,  -8059,  -8157,  -8254,  -8351,  -8448,  -8545,  -8642,  -8739,  -8836,  -8933,  -9030,
    -9126,  -9223,  -9319,  -9416,  -9512,  -9608,  -9704,  -9800,  -9896,  -9992,  -10087, -10183,
    -10278, -10374, -10469, -10564, -10659, -10754, -10849, -10944, -11039, -11133, -11228, -11322,
    -11417, -11511, -11605, -11699, -11793, -11886, -11980, -12074, -12167, -12260, -12353, -12446,
    -12539, -12632, -12725, -12817, -12910, -13002, -13094, -13187, -13279, -13370, -13462, -13554,
    -13645, -13736, -13828, -13919, -14010, -14101, -14191, -14282, -14372, -14462, -14553, -14643,
    -14732, -14822, -14912, -15001, -15090, -15180, -15269, -15358, -15446, -15535, -15623, -15712,
    -15800, -15888, -15976, -16063, -16151, -16238, -16325, -16413, -16499, -16586, -16673, -16759,
    -16846, -16932, -17018, -17104, -17189, -17275, -17360, -17445, -17530, -17615, -17700, -17784,
    -17869, -17953, -18037, -18121, -18204, -18288, -18371, -18454, -18537, -18620, -18703, -18785,
    -18868, -18950, -19032, -19113, -19195, -19276, -19357, -19438, -19519, -19600, -19680, -19761,
    -19841, -19921, -20000, -20080, -20159, -20238, -20317, -20396, -20475, -20553, -20631, -20709,
    -20787, -20865, -20942, -21019, -21096, -21173, -21250, -21326, -21403, -21479, -21554, -21630,
    -21705, -21781, -21856, -21930, -22005, -22079, -22154, -22227, -22301, -22375, -22448, -22521,
    -22594, -22667, -22739, -22812, -22884, -22956, -23027, -23099, -23170, -23241, -23311, -23382,
    -23452, -23522, -23592, -23662, -23731, -23801, -23870, -23938, -24007, -24075, -24143, -24211,
    -24279, -24346, -24413, -24480, -24547, -24613, -24680, -24746, -24811, -24877, -24942, -25007,
    -25072, -25137, -25201, -25265, -25329, -25393, -25456, -25519, -25582, -25645, -25708, -25770,
    -25832, -25893, -25955, -26016, -26077, -26138, -26198, -26259, -26319, -26378, -26438, -26497,
    -26556, -26615, -26674, -26732, -26790, -26848, -26905, -26962, -27019, -27076, -27133, -27189,
    -27245, -27300, -27356, -27411, -27466, -27521, -27575, -27629, -27683, -27737, -27790, -27843,
    -27896, -27949, -28001, -28053, -28105, -28157, -28208, -28259, -28310, -28360, -28411, -28460,
    -28510, -28560, -28609, -28658, -28706, -28755, -28803, -28850, -28898, -28945, -28992, -29039,
    -29085, -29131, -29177, -29223, -29268, -29313, -29358, -29403, -29447, -29491, -29534, -29578,
    -29621, -29664, -29706, -29749, -29791, -29832, -29874, -29915, -29956, -29997, -30037, -30077,
    -30117, -30156, -30195, -30234, -30273, -30311, -30349, -30387, -30424, -30462, -30498, -30535,
    -30571, -30607, -30643, -30679, -30714, -30749, -30783, -30818, -30852, -30885, -30919, -30952,
    -30985, -31017, -31050, -31082, -31113, -31145, -31176, -31206, -31237, -31267, -31297, -31327,
    -31356, -31385, -31414, -31442, -31470, -31498, -31526, -31553, -31580, -31607, -31633, -31659,
    -31685, -31710, -31736, -31760, -31785, -31809, -31833, -31857, -31880, -31903, -31926, -31949,
    -31971, -31993, -32014, -32036, -32057, -32077, -32098, -32118, -32137, -32157, -32176, -32195,
    -32213, -32232, -32250, -32267, -32285, -32302, -32318, -32335, -32351, -32367, -32382, -32397,
    -32412, -32427, -32441, -32455, -32469, -32482, -32495, -32508, -32521, -32533, -32545, -32556,
    -32567, -32578, -32589, -32599, -32609, -32619, -32628, -32637, -32646, -32655, -32663, -32671,
    -32678, -32685, -32692, -32699, -32705, -32711, -32717, -32722, -32728, -32732, -32737, -32741,
    -32745, -32748, -32752, -32755, -32757, -32759, -32761, -32763, -32765, -32766, -32766, -32767,
    -32767, -32767, -32766, -32766, -32765, -32763, -32761, -32759, -32757, -32755, -32752, -32748,
    -32745, -32741, -32737, -32732, -32728, -32722, -32717, -32711, -32705, -32699, -32692, -32685,
    -32678, -32671, -32663, -32655, -32646, -32637, -32628, -32619, -32609, -32599, -32589, -32578,
    -32567, -32556, -32545, -32533, -32521, -32508, -32495, -32482, -32469, -32455, -32441, -32427,
    -32412, -32397, -32382, -32367, -32351, -32335, -32318, -32302, -32285, -32267, -32250, -32232,
    -32213, -32195, -32176, -32157, -32137, -32118, -32098, -32077, -32057, -32036, -32014, -31993,
    -31971, -31949, -31926, -31903, -31880, -31857, -31833, -31809, -31785, -31760, -31736, -31710,
    -31685, -31659, -31633, -31607, -31580, -31553, -31526, -31498, -31470, -31442, -31414, -31385,
    -31356, -31327, -31297, -31267, -31237, -31206, -31176, -31145, -31113, -31082, -31050, -31017,
    -30985, -30952, -30919, -30885, -30852, -30818, -30783, -30749, -30714, -30679, -30643, -30607,
    -30571, -30535, -30498, -30462, -30424, -30387, -30349, -30311, -30273, -30234, -30195, -30156,
    -30117, -30077, -30037, -29997, -29956, -29915, -29874, -29832, -29791, -29749, -29706, -29664,
    -29621, -29578, -29534, -29491, -29447, -29403, -29358, -29313, -29268, -29223, -29177, -29131,
    -29085, -29039, -28992, -28945, -28898, -28850, -28803, -28755, -28706, -28658, -28609, -28560,
    -28510, -28460, -28411, -28360, -28310, -28259, -28208, -28157, -28105, -28053, -28001, -27949,
    -27896, -27843, -27790, -27737, -27683, -27629, -27575, -27521, -27466, -27411, -27356, -27300,
    -27245, -27189, -27133, -27076, -27019, -26962, -26905, -26848, -26790, -26732, -26674, -26615,
    -26556, -26497, -26438, -26378, -26319, -26259, -26198, -26138, -26077, -26016, -25955, -25893,
    -25832, -25770, -25708, -25645, -25582, -25519, -25456, -25393, -25329, -25265, -25201, -25137,
    -25072, -25007, -24942, -24877, -24811, -24746, -24680, -24613, -24547, -24480, -24413, -24346,
    -24279, -24211, -24143, -24075, -24007, -23938, -23870, -23801, -23731, -23662, -23592, -23522,
    -23452, -23382, -23311, -23241, -23170, -23099, -23027, -22956, -22884, -22812, -22739, -22667,
    -22594, -22521, -22448, -22375, -22301, -22227, -22154, -22079, -22005, -21930, -21856, -21781,
    -21705, -21630, -21554, -21479, -21403, -21326, -21250, -21173, -21096, -21019, -20942, -20865,
    -20787, -20709, -20631, -20553, -20475, -20396, -20317, -20238, -20159, -20080, -20000, -19921,
    -19841, -19761, -19680, -19600, -19519, -19438, -19357, -19276, -19195, -19113, -19032, -18950,
    -18868, -18785, -18703, -18620, -18537, -18454, -18371, -18288, -18204, -18121, -18037, -17953,
    -17869, -17784, -17700, -17615, -17530, -17445, -17360, -17275, -17189, -17104, -17018, -16932,
    -16846, -16759, -16673, -16586, -16499, -16413, -16325, -16238, -16151, -16063, -15976, -15888,
    -15800, -15712, -15623, -15535, -15446, -15358, -15269, -15180, -15090, -15001, -14912, -14822,
    -14732, -14643, -14553, -14462, -14372, -14282, -14191, -14101, -14010, -13919, -13828, -13736,
    -13645, -13554, -13462, -13370, -13279, -13187, -13094, -13002, -12910, -12817, -12725, -12632,
    -12539, -12446, -12353, -12260, -12167, -12074, -11980, -11886, -11793, -11699, -11605, -11511,
    -11417, -11322, -11228, -11133, -11039, -10944, -10849, -10754, -10659, -10564, -10469, -10374,
    -10278, -10183, -10087, -9992,  -9896,  -9800,  -9704,  -9608,  -9512,  -9416,  -9319,  -9223,
    -9126,  -9030,  -8933,  -8836,  -8739,  -8642,  -8545,  -8448,  -8351,  -8254,  -8157,  -8059,
    -7962,  -7864,  -7767,  -7669,  -7571,  -7473,  -7375,  -7277,  -7179,  -7081,  -6983,  -6885,
    -6786,  -6688,  -6590,  -6491,  -6393,  -6294,  -6195,  -6096,  -5998,  -5899,  -5800,  -5701,
    -5602,  -5503,  -5404,  -5305,  -5205,  -5106,  -5007,  -4907,  -4808,  -4708,  -4609,  -4509,
    -4410,  -4310,  -4210,  -4111,  -4011,  -3911,  -3811,  -3712,  -3612,  -3512,  -3412,  -3312,
    -3212,  -3112,  -3012,  -2911,  -2811,  -2711,  -2611,  -2511,  -2410,  -2310,  -2210,  -2110,
    -2009,  -1909,  -1809,  -1708,  -1608,  -1507,  -1407,  -1307,  -1206,  -1106,  -1005,  -905,
    -804,   -704,   -603,   -503,   -402,   -302,   -201,   -101

};

inline std::vector<float> GenerateSine(std::size_t frames, std::uint32_t sample_rate,
                                       std::uint32_t frequency_hz, float amplitude = 0.5f) {
  std::vector<float> output(frames, 0.0f);
  if (frames == 0 || sample_rate == 0) {
    return output;
  }
  constexpr std::uint64_t kPhaseFractionBits = 32;
  const std::uint64_t numerator =
      static_cast<std::uint64_t>(frequency_hz) * kSineTableSize * (1ull << kPhaseFractionBits);
  const std::uint64_t phase_increment = (numerator + sample_rate / 2u) / sample_rate;
  std::uint64_t phase = 0;
  for (std::size_t i = 0; i < frames; ++i) {
    const std::size_t index =
        static_cast<std::size_t>((phase >> kPhaseFractionBits) % kSineTableSize);
    const float sample = static_cast<float>(kSineTable[index]) / 32768.0f;
    output[i] = sample * amplitude;
    phase += phase_increment;
  }
  return output;
}

inline std::vector<float> GenerateImpulse(std::size_t frames, std::size_t tap_index,
                                          float amplitude = 1.0f) {
  std::vector<float> output(frames, 0.0f);
  if (tap_index < frames) {
    output[tap_index] = amplitude;
  }
  return output;
}

inline std::vector<float> GenerateDc(std::size_t frames, float amplitude) {
  return std::vector<float>(frames, amplitude);
}

// ---------------------------------------------------------------------------------------------
// Integer-exact pattern for lossless twins (FLAC, WAV, AIFF fixtures and writer round trips).
//
// IntegerPatternSample is a pure function of (bits, seed, frame, channel): no libm, no state, so
// a test regenerates exactly the source a fixture was encoded from, at any frame, in any order.
// Frames are cut into 256-frame segments that repeat every 2 048 frames:
//   0 full-range noise        4 low-level noise (about 2^-10 of full scale)
//   1 full-scale triangle     5 silence with one full-scale impulse
//   2 full-scale sawtooth     6 half-scale noise
//   3 boundary values         7 per-channel DC
// Segments 1 to 3 reach the two's-complement minimum and maximum of `bits` exactly.
// ---------------------------------------------------------------------------------------------
namespace synth_detail {

// splitmix64 finaliser: a counter-based integer hash.
inline std::uint64_t Mix64(std::uint64_t x) {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

inline std::uint64_t FrameHash(std::uint64_t seed, std::uint64_t frame, std::uint64_t channel) {
  return Mix64(seed * 0xd6e8feb86659fd93ull + frame * 0x9e3779b97f4a7c15ull + channel + 1u);
}

} // namespace synth_detail

inline constexpr std::uint64_t kIntegerPatternSegment = 256;
inline constexpr std::uint64_t kIntegerPatternPeriod = 8 * kIntegerPatternSegment;

// Signed value in [-2^(bits-1), 2^(bits-1) - 1]; bits is 8 to 32.
inline std::int32_t IntegerPatternSample(int bits, std::uint64_t frame, std::uint16_t channel,
                                         std::uint64_t seed = 1) {
  const std::int64_t max_value = (std::int64_t{1} << (bits - 1)) - 1;
  const std::int64_t min_value = -max_value - 1;
  const std::int64_t span = max_value - min_value;
  const std::uint64_t segment = (frame / kIntegerPatternSegment) % 8;
  const std::uint64_t pos = frame % kIntegerPatternSegment;
  const std::uint64_t hash = synth_detail::FrameHash(seed, frame, channel);
  // Top `bits` bits of the hash, as a two's-complement value.
  const std::int64_t noise = static_cast<std::int64_t>(hash >> (64 - bits)) + min_value;
  std::int64_t value = 0;
  switch (segment) {
  case 0:
    value = noise;
    break;
  case 1: {
    const std::uint64_t period = 128u + 16u * (channel % 8u);
    const std::uint64_t half = period / 2u;
    const std::uint64_t t = pos % period;
    const std::int64_t rise = static_cast<std::int64_t>(t <= half ? t : period - t);
    value = min_value + span * rise / static_cast<std::int64_t>(half);
    break;
  }
  case 2: {
    const std::uint64_t step = (channel % 2u) == 0u ? pos : kIntegerPatternSegment - 1u - pos;
    value = min_value + span * static_cast<std::int64_t>(step) /
                            static_cast<std::int64_t>(kIntegerPatternSegment - 1u);
    break;
  }
  case 3: {
    const std::int64_t table[8] = {min_value, max_value, 0, -1, 1, min_value + 1, max_value - 1, 0};
    value = table[(pos + channel) % 8u];
    break;
  }
  case 4: {
    const int shift = bits > 10 ? bits - 10 : 0;
    const std::int64_t amplitude = std::int64_t{1} << shift;
    value =
        static_cast<std::int64_t>(hash % static_cast<std::uint64_t>(2 * amplitude + 1)) - amplitude;
    break;
  }
  case 5:
    value = pos == 100u ? max_value : 0;
    break;
  case 6:
    value = noise / 2;
    break;
  default:
    value = (channel % 2u) == 0u ? max_value / 3 : min_value / 3;
    break;
  }
  return static_cast<std::int32_t>(value);
}

// Interleaved frames x channels.
inline std::vector<std::int32_t> GenerateIntegerPattern(int bits, std::uint16_t channels,
                                                        std::uint64_t frames,
                                                        std::uint64_t seed = 1) {
  std::vector<std::int32_t> output;
  output.reserve(static_cast<std::size_t>(frames) * channels);
  for (std::uint64_t frame = 0; frame < frames; ++frame) {
    for (std::uint16_t channel = 0; channel < channels; ++channel) {
      output.push_back(IntegerPatternSample(bits, frame, channel, seed));
    }
  }
  return output;
}

// ---------------------------------------------------------------------------------------------
// Float building blocks and the tonal signal used for lossy fixtures.
// ---------------------------------------------------------------------------------------------

inline constexpr double kSynthPi = 3.14159265358979323846;

// Uniform noise in [-amplitude, amplitude), a pure function of (seed, frame).
inline std::vector<float> GenerateNoiseBurst(std::size_t frames, std::uint64_t seed,
                                             float amplitude = 0.5f) {
  std::vector<float> output(frames);
  for (std::size_t i = 0; i < frames; ++i) {
    const std::uint64_t hash = synth_detail::FrameHash(seed, i, 0);
    const double unit = static_cast<double>(hash >> 40) / 8388608.0 - 1.0; // 24 bits -> [-1, 1)
    output[i] = static_cast<float>(unit * static_cast<double>(amplitude));
  }
  return output;
}

// Linear chirp from f0_hz to f1_hz over frames, Hann-windowed (zero outside), mono.
inline std::vector<float> GenerateChirp(std::size_t frames, std::uint32_t sample_rate, double f0_hz,
                                        double f1_hz, float amplitude = 0.25f) {
  std::vector<float> output(frames, 0.0f);
  if (frames < 2 || sample_rate == 0) {
    return output;
  }
  const double duration = static_cast<double>(frames) / static_cast<double>(sample_rate);
  const double rate_of_change = (f1_hz - f0_hz) / duration;
  for (std::size_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(sample_rate);
    const double phase = 2.0 * kSynthPi * (f0_hz * t + 0.5 * rate_of_change * t * t);
    const double window = std::sin(kSynthPi * static_cast<double>(i) / static_cast<double>(frames));
    output[i] =
        static_cast<float>(static_cast<double>(amplitude) * window * window * std::sin(phase));
  }
  return output;
}

// Sine burst inside `frames` of silence: cosine phase so the first burst sample is at full
// amplitude (a sharp onset at exactly burst_start), 64-frame raised-cosine fade at the end.
inline std::vector<float> GenerateToneBurst(std::size_t frames, std::uint32_t sample_rate,
                                            double frequency_hz, std::size_t burst_start,
                                            std::size_t burst_length, float amplitude = 0.5f) {
  std::vector<float> output(frames, 0.0f);
  constexpr std::size_t kFade = 64;
  for (std::size_t i = 0; i < burst_length && burst_start + i < frames; ++i) {
    double gain = 1.0;
    if (burst_length > kFade && i >= burst_length - kFade) {
      const double u = static_cast<double>(i - (burst_length - kFade)) / static_cast<double>(kFade);
      gain = 0.5 * (1.0 + std::cos(kSynthPi * u));
    }
    const double phase =
        2.0 * kSynthPi * frequency_hz * static_cast<double>(i) / static_cast<double>(sample_rate);
    output[burst_start + i] =
        static_cast<float>(static_cast<double>(amplitude) * gain * std::cos(phase));
  }
  return output;
}

// Where the parts of GenerateTonalTestSignal sit. Valid for frames >= kTonalMinFrames; the
// marker is always past 2 048 frames and at least 512 frames before the end.
inline constexpr std::uint64_t kTonalMinFrames = 6000;

struct TonalSignalLayout {
  std::uint64_t chirp_start = 0;
  std::uint64_t chirp_length = 0;
  std::uint64_t marker_frame = 0; // first frame of the tone burst on every channel
  std::uint64_t burst_length = 0;
};

inline TonalSignalLayout TonalLayout(std::uint64_t frames) {
  TonalSignalLayout layout;
  layout.chirp_start = frames / 8;
  layout.chirp_length = frames / 4;
  layout.marker_frame = std::max<std::uint64_t>(frames * 11 / 20, 3072);
  const std::uint64_t room =
      frames > layout.marker_frame + 512 ? frames - layout.marker_frame - 512 : 0;
  layout.burst_length = std::min<std::uint64_t>(frames / 8, room);
  return layout;
}

// Per-channel steady sine frequency (distinct on every channel, so a channel swap is
// detectable) and the burst's per-channel frequency.
inline double TonalSteadyHz(std::uint16_t channel) {
  return 300.0 + 90.0 * channel;
}
inline double TonalBurstHz(std::uint16_t channel) {
  return 1000.0 + 250.0 * channel;
}

inline constexpr float kTonalSteadyAmplitude = 0.05f;
inline constexpr float kTonalChirpAmplitude = 0.12f;
inline constexpr float kTonalBurstAmplitude = 0.5f;

// One channel of the tonal test signal: a quiet steady sine, a short windowed chirp in the first
// half and, at TonalLayout(frames).marker_frame, a loud tone burst. Peak 0.55 (no clipping).
inline std::vector<float> GenerateTonalChannel(std::uint32_t sample_rate, std::uint16_t channel,
                                               std::uint64_t frames) {
  const std::size_t count = static_cast<std::size_t>(frames);
  const TonalSignalLayout layout = TonalLayout(frames);
  std::vector<float> output(count);
  const double steady_hz = TonalSteadyHz(channel);
  for (std::size_t i = 0; i < count; ++i) {
    const double phase =
        2.0 * kSynthPi * steady_hz * static_cast<double>(i) / static_cast<double>(sample_rate);
    output[i] = static_cast<float>(static_cast<double>(kTonalSteadyAmplitude) * std::sin(phase));
  }
  const double chirp_end_hz = std::min(4000.0, static_cast<double>(sample_rate) / 5.0);
  const std::vector<float> chirp =
      GenerateChirp(static_cast<std::size_t>(layout.chirp_length), sample_rate, 200.0, chirp_end_hz,
                    kTonalChirpAmplitude);
  for (std::size_t i = 0; i < chirp.size(); ++i) {
    output[static_cast<std::size_t>(layout.chirp_start) + i] += chirp[i];
  }
  const std::vector<float> burst = GenerateToneBurst(
      count, sample_rate, TonalBurstHz(channel), static_cast<std::size_t>(layout.marker_frame),
      static_cast<std::size_t>(layout.burst_length), kTonalBurstAmplitude);
  for (std::size_t i = 0; i < count; ++i) {
    output[i] += burst[i];
  }
  return output;
}

// Interleaved frames x channels.
inline std::vector<float> GenerateTonalTestSignal(std::uint32_t sample_rate, std::uint16_t channels,
                                                  std::uint64_t frames) {
  const std::size_t count = static_cast<std::size_t>(frames);
  std::vector<float> output(count * channels);
  for (std::uint16_t channel = 0; channel < channels; ++channel) {
    const std::vector<float> one = GenerateTonalChannel(sample_rate, channel, frames);
    for (std::size_t i = 0; i < count; ++i) {
      output[i * channels + channel] = one[i];
    }
  }
  return output;
}

} // namespace orpheus::tests::support
