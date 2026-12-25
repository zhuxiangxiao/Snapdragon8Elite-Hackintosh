/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_AUTO_ANDROID_BRIGHTNESS_H
#define PIANO_AUTO_ANDROID_BRIGHTNESS_H

#include <stdint.h>

enum {
    PA_SDR_MIN_DBV = 8, PA_SDR_MAX_DBV = 2047,
    PA_SDR_MIN_CODE = 178, PA_SDR_MAX_CODE = 1952, PA_HBM_MAX_CODE = 2047,
    PA_SDR_MAX_FIXED = 600 << 16,
};
/* CRC-32 of the observed (DBV, code) pairs serialized as little-endian uint16_t. */
#define PA_SDR_MAP_CRC 0x9673290eu

/* Piano SDR requests observed on Android. Each pair is panel DBV and KTZ8866 code.
 * The off pair is retained as evidence; lit targets use the interval 8..2047. */
static const uint16_t pa_sdr_points[][2] = {
    {0, 0}, {8, 178}, {9, 190}, {10, 220}, {11, 250}, {12, 250}, {13, 286},
    {14, 318}, {15, 347}, {16, 347}, {17, 374}, {18, 399}, {19, 422}, {20, 422},
    {21, 444}, {22, 464}, {23, 483}, {24, 483}, {25, 501}, {26, 518}, {27, 534},
    {28, 534}, {29, 550}, {30, 565}, {31, 579}, {32, 579}, {33, 593}, {34, 606},
    {35, 618}, {36, 618}, {37, 630}, {38, 642}, {39, 653}, {40, 653}, {41, 664},
    {42, 675}, {43, 685}, {44, 685}, {45, 695}, {46, 704}, {47, 714}, {48, 714},
    {49, 723}, {50, 732}, {51, 740}, {52, 740}, {53, 749}, {54, 757}, {55, 765},
    {56, 765}, {57, 773}, {58, 780}, {59, 788}, {60, 788}, {61, 795}, {62, 802},
    {63, 809}, {64, 809}, {65, 816}, {66, 823}, {67, 829}, {68, 829}, {69, 835},
    {70, 842}, {71, 848}, {72, 848}, {73, 854}, {74, 860}, {75, 866}, {76, 866},
    {77, 872}, {78, 877}, {79, 883}, {80, 883}, {81, 888}, {82, 894}, {83, 899},
    {84, 899}, {85, 904}, {86, 909}, {88, 914}, {89, 919}, {90, 924}, {91, 929},
    {92, 929}, {93, 934}, {94, 938}, {95, 943}, {96, 943}, {97, 948}, {98, 952},
    {99, 957}, {100, 957}, {102, 965}, {103, 970}, {104, 970}, {105, 974}, {106, 978},
    {107, 982}, {108, 982}, {109, 986}, {110, 990}, {111, 994}, {112, 994}, {114, 1002},
    {116, 1006}, {117, 1009}, {118, 1013}, {119, 1017}, {120, 1017}, {121, 1021}, {122, 1024},
    {123, 1028}, {124, 1028}, {125, 1031}, {126, 1035}, {127, 1038}, {128, 1038}, {130, 1045},
    {132, 1048}, {134, 1055}, {135, 1058}, {136, 1058}, {137, 1061}, {138, 1065}, {139, 1068},
    {141, 1071}, {143, 1077}, {144, 1077}, {145, 1080}, {146, 1083}, {148, 1086}, {149, 1089},
    {150, 1092}, {151, 1095}, {153, 1098}, {154, 1101}, {155, 1103}, {156, 1103}, {157, 1106},
    {158, 1109}, {159, 1112}, {160, 1112}, {161, 1115}, {162, 1117}, {163, 1120}, {164, 1120},
    {165, 1123}, {166, 1125}, {167, 1128}, {168, 1128}, {170, 1133}, {171, 1136}, {172, 1136},
    {173, 1138}, {174, 1141}, {175, 1143}, {176, 1143}, {177, 1146}, {178, 1148}, {180, 1151},
    {181, 1153}, {182, 1156}, {183, 1158}, {184, 1158}, {185, 1160}, {186, 1163}, {187, 1165},
    {189, 1167}, {190, 1170}, {191, 1172}, {192, 1172}, {193, 1174}, {194, 1177}, {196, 1179},
    {197, 1181}, {198, 1183}, {199, 1185}, {200, 1185}, {201, 1188}, {202, 1190}, {203, 1192},
    {205, 1194}, {207, 1198}, {209, 1201}, {210, 1203}, {211, 1205}, {212, 1205}, {213, 1207},
    {214, 1209}, {215, 1211}, {216, 1211}, {217, 1213}, {218, 1215}, {219, 1217}, {220, 1217},
    {221, 1219}, {222, 1221}, {223, 1223}, {224, 1223}, {225, 1225}, {226, 1227}, {227, 1229},
    {228, 1229}, {229, 1231}, {230, 1233}, {231, 1234}, {232, 1234}, {233, 1236}, {234, 1238},
    {235, 1240}, {236, 1240}, {237, 1242}, {238, 1244}, {239, 1246}, {240, 1246}, {241, 1247},
    {242, 1249}, {243, 1251}, {244, 1251}, {245, 1253}, {246, 1255}, {247, 1256}, {248, 1256},
    {249, 1258}, {250, 1260}, {251, 1262}, {252, 1262}, {253, 1263}, {254, 1265}, {255, 1267},
    {256, 1267}, {257, 1269}, {258, 1270}, {259, 1272}, {260, 1272}, {261, 1274}, {262, 1275},
    {263, 1277}, {264, 1277}, {265, 1279}, {266, 1280}, {267, 1282}, {268, 1282}, {269, 1284},
    {270, 1285}, {271, 1287}, {272, 1287}, {273, 1289}, {274, 1290}, {275, 1292}, {276, 1292},
    {277, 1293}, {278, 1295}, {279, 1296}, {280, 1296}, {281, 1298}, {282, 1300}, {283, 1301},
    {284, 1301}, {285, 1303}, {286, 1304}, {287, 1306}, {288, 1306}, {289, 1307}, {290, 1309},
    {291, 1310}, {292, 1310}, {293, 1312}, {294, 1313}, {295, 1315}, {296, 1315}, {297, 1316},
    {298, 1318}, {299, 1319}, {300, 1319}, {301, 1321}, {302, 1322}, {303, 1324}, {304, 1324},
    {305, 1325}, {306, 1326}, {307, 1328}, {308, 1328}, {309, 1329}, {310, 1331}, {311, 1332},
    {312, 1332}, {313, 1334}, {314, 1335}, {315, 1336}, {316, 1336}, {317, 1338}, {318, 1339},
    {319, 1340}, {320, 1340}, {321, 1342}, {322, 1343}, {323, 1345}, {324, 1345}, {325, 1346},
    {326, 1347}, {327, 1349}, {328, 1349}, {329, 1350}, {330, 1351}, {331, 1353}, {332, 1353},
    {333, 1354}, {334, 1355}, {335, 1357}, {336, 1357}, {337, 1358}, {338, 1359}, {339, 1360},
    {356, 1376}, {371, 1390}, {372, 1390}, {373, 1391}, {374, 1392}, {375, 1394}, {376, 1394},
    {377, 1395}, {378, 1396}, {379, 1397}, {380, 1397}, {381, 1398}, {382, 1399}, {383, 1401},
    {384, 1401}, {385, 1402}, {386, 1403}, {388, 1404}, {389, 1405}, {391, 1407}, {392, 1407},
    {394, 1410}, {395, 1411}, {397, 1412}, {398, 1413}, {400, 1414}, {402, 1416}, {403, 1417},
    {405, 1418}, {408, 1421}, {409, 1422}, {410, 1423}, {412, 1424}, {413, 1425}, {414, 1426},
    {415, 1427}, {416, 1427}, {417, 1428}, {418, 1429}, {420, 1430}, {422, 1432}, {423, 1433},
    {424, 1433}, {425, 1434}, {427, 1436}, {428, 1436}, {430, 1438}, {431, 1439}, {433, 1440},
    {435, 1442}, {436, 1442}, {437, 1443}, {439, 1445}, {440, 1445}, {441, 1446}, {442, 1447},
    {444, 1448}, {445, 1449}, {446, 1450}, {447, 1451}, {448, 1451}, {450, 1453}, {451, 1454},
    {452, 1454}, {453, 1455}, {454, 1456}, {455, 1457}, {456, 1457}, {457, 1458}, {458, 1459},
    {459, 1460}, {460, 1460}, {462, 1462}, {463, 1463}, {464, 1463}, {465, 1464}, {466, 1465},
    {467, 1466}, {468, 1466}, {469, 1467}, {470, 1468}, {471, 1469}, {472, 1469}, {473, 1470},
    {474, 1470}, {475, 1471}, {476, 1471}, {477, 1472}, {478, 1473}, {479, 1474}, {480, 1474},
    {481, 1475}, {482, 1476}, {483, 1477}, {484, 1477}, {485, 1478}, {486, 1479}, {487, 1480},
    {488, 1480}, {489, 1481}, {490, 1481}, {491, 1482}, {492, 1482}, {493, 1483}, {494, 1484},
    {495, 1485}, {496, 1485}, {497, 1486}, {498, 1487}, {499, 1488}, {500, 1488}, {501, 1489},
    {502, 1489}, {503, 1490}, {504, 1490}, {505, 1491}, {514, 1497}, {523, 1503}, {531, 1508},
    {533, 1509}, {542, 1515}, {552, 1520}, {557, 1523}, {561, 1526}, {571, 1532}, {582, 1538},
    {585, 1540}, {592, 1543}, {602, 1549}, {613, 1555}, {624, 1561}, {635, 1567}, {641, 1570},
    {646, 1572}, {658, 1578}, {670, 1584}, {682, 1590}, {694, 1596}, {698, 1598}, {706, 1602},
    {719, 1608}, {726, 1611}, {731, 1613}, {744, 1619}, {754, 1623}, {758, 1625}, {771, 1631},
    {782, 1635}, {785, 1636}, {799, 1643}, {809, 1646}, {813, 1648}, {827, 1654}, {836, 1657},
    {842, 1660}, {857, 1665}, {864, 1668}, {872, 1671}, {888, 1677}, {890, 1678}, {903, 1683},
    {917, 1688}, {920, 1689}, {936, 1694}, {944, 1697}, {953, 1700}, {969, 1706}, {970, 1706},
    {987, 1712}, {996, 1715}, {1004, 1717}, {1022, 1723}, {1040, 1729}, {1048, 1731}, {1059, 1735},
    {1074, 1740}, {1078, 1741}, {1098, 1747}, {1100, 1747}, {1118, 1753}, {1125, 1755}, {1139, 1759},
    {1150, 1762}, {1159, 1765}, {1175, 1769}, {1181, 1771}, {1200, 1776}, {1202, 1777}, {1224, 1783},
    {1225, 1783}, {1246, 1789}, {1250, 1790}, {1268, 1794}, {1274, 1796}, {1291, 1800}, {1299, 1802},
    {1313, 1806}, {1323, 1809}, {1347, 1814}, {1358, 1817}, {1371, 1820}, {1381, 1822}, {1395, 1826},
    {1404, 1828}, {1418, 1831}, {1427, 1833}, {1442, 1837}, {1450, 1839}, {1465, 1842}, {1474, 1844},
    {1488, 1847}, {1497, 1849}, {1512, 1852}, {1520, 1854}, {1535, 1857}, {1544, 1859}, {1553, 1861},
    {1568, 1864}, {1571, 1865}, {1580, 1867}, {1589, 1869}, {1592, 1869}, {1598, 1871}, {1607, 1873},
    {1616, 1874}, {1625, 1876}, {1634, 1878}, {1640, 1879}, {1642, 1880}, {1651, 1881}, {1660, 1883},
    {1664, 1884}, {1669, 1885}, {1678, 1887}, {1687, 1889}, {1688, 1889}, {1695, 1890}, {1704, 1892},
    {1711, 1893}, {1713, 1893}, {1721, 1895}, {1730, 1897}, {1735, 1898}, {1739, 1899}, {1748, 1900},
    {1756, 1902}, {1758, 1902}, {1765, 1903}, {1773, 1905}, {1782, 1907}, {1783, 1907}, {1791, 1908},
    {1799, 1910}, {1806, 1911}, {1808, 1911}, {1816, 1913}, {1825, 1914}, {1829, 1915}, {1833, 1916},
    {1842, 1917}, {1850, 1919}, {1851, 1919}, {1858, 1920}, {1867, 1922}, {1874, 1923}, {1875, 1923},
    {1884, 1925}, {1892, 1926}, {1895, 1927}, {1900, 1928}, {1909, 1929}, {1916, 1930}, {1917, 1931},
    {1925, 1932}, {1933, 1933}, {1936, 1934}, {1942, 1935}, {1950, 1936}, {1955, 1937}, {1958, 1938},
    {1966, 1939}, {1972, 1940}, {1975, 1940}, {1983, 1942}, {1989, 1943}, {1991, 1943}, {1999, 1944},
    {2003, 1945}, {2007, 1946}, {2015, 1947}, {2017, 1947}, {2023, 1948}, {2027, 1949}, {2031, 1950},
    {2038, 1951}, {2041, 1951}, {2045, 1952}, {2047, 1952},
};

static inline uint16_t pa_sdr_code_at_dbv(uint16_t dbv)
{
    const unsigned end = sizeof pa_sdr_points / sizeof pa_sdr_points[0] - 1;
    if (dbv >= PA_SDR_MAX_DBV) return PA_SDR_MAX_CODE;
    unsigned lo = 0, hi = end;
    while (hi - lo > 1) {
        const unsigned mid = lo + (hi - lo) / 2;
        if (pa_sdr_points[mid][0] <= dbv) lo = mid;
        else hi = mid;
    }
    const uint16_t span = pa_sdr_points[hi][0] - pa_sdr_points[lo][0];
    return pa_sdr_points[lo][1] + ((dbv - pa_sdr_points[lo][0]) *
           (pa_sdr_points[hi][1] - pa_sdr_points[lo][1]) + span / 2) / span;
}

/* Loaded 2..600 declared-nit segment: normalized DBV fractions .001709819 and
 * .499755740, times 4095, rounded to millionths of one DBV. */
#define PA_SDR_DBV_OFFSET 7001709ull
#define PA_SDR_DBV_SPAN 2039498046ull

static inline uint16_t pa_sdr_dbv(uint32_t nits_fixed)
{
    if (nits_fixed >= PA_SDR_MAX_FIXED) return PA_SDR_MAX_DBV;
    if (nits_fixed <= (2u << 16)) return PA_SDR_MIN_DBV;
    const uint64_t span = 598ull << 16;
    const uint64_t dbv = (PA_SDR_DBV_OFFSET * span + (nits_fixed - (2u << 16)) * PA_SDR_DBV_SPAN +
                          500000 * span) / (1000000 * span);
    return dbv < PA_SDR_MIN_DBV ? (uint16_t)PA_SDR_MIN_DBV : (uint16_t)dbv;
}

static inline uint16_t pa_sdr_code(uint32_t nits_fixed)
{
    return pa_sdr_code_at_dbv(pa_sdr_dbv(nits_fixed));
}

/* The same quantized mapping inverted. Take the midpoint of a plateau in DBV
 * space, or interpolate between adjacent DBVs when the code was skipped.
 * The calibrated interval pins the first lit DBV and the exact SDR endpoint. */
static inline uint32_t pa_sdr_fixed_for_code(uint16_t code)
{
    if (code >= PA_SDR_MAX_CODE) return PA_SDR_MAX_FIXED;
    uint32_t dbv_micro = PA_SDR_MIN_DBV * 1000000u;
    if (code > PA_SDR_MIN_CODE) {
        uint16_t lo = PA_SDR_MIN_DBV, hi = PA_SDR_MAX_DBV;
        while (hi - lo > 1) {
            const uint16_t mid = lo + (hi - lo) / 2;
            if (pa_sdr_code_at_dbv(mid) < code) lo = mid;
            else hi = mid;
        }
        const uint16_t low_code = pa_sdr_code_at_dbv(lo);
        const uint16_t high_code = pa_sdr_code_at_dbv(hi);
        if (high_code != code) {
            const uint16_t span = high_code - low_code;
            dbv_micro = lo * 1000000u + ((code - low_code) * 1000000u + span / 2) / span;
        } else {
            const uint16_t first = hi;
            lo = first;
            hi = PA_SDR_MAX_DBV;
            while (hi - lo > 1) {
                const uint16_t mid = lo + (hi - lo) / 2;
                if (pa_sdr_code_at_dbv(mid) == code) lo = mid;
                else hi = mid;
            }
            dbv_micro = (first + lo) * 500000u;
        }
    }
    return (2u << 16) + (uint32_t)(((dbv_micro - PA_SDR_DBV_OFFSET) * (598ull << 16) +
                                   PA_SDR_DBV_SPAN / 2) / PA_SDR_DBV_SPAN);
}

static inline uint32_t pa_sdr_millinits(uint32_t nits_fixed)
{
    return (uint32_t)(((uint64_t)nits_fixed * 1000 + 32768) >> 16);
}

/* Round the advertised floor up to whole millinits. The native API reads it
 * back as nits and truncates signed 16.16; use that same representable bound. */
static inline uint32_t pa_sdr_floor_fixed(uint16_t floor)
{
    const uint64_t milli = ((uint64_t)pa_sdr_fixed_for_code(floor) * 1000 + 65535) >> 16;
    return (uint32_t)((milli << 16) / 1000);
}

static inline uint32_t pa_sdr_linear_fixed(uint16_t floor, uint16_t code)
{
    const uint32_t lo = pa_sdr_floor_fixed(floor), span = PA_SDR_MAX_CODE - floor;
    if (code <= floor) return lo;
    if (code >= PA_SDR_MAX_CODE) return PA_SDR_MAX_FIXED;
    return lo + (uint32_t)(((uint64_t)(PA_SDR_MAX_FIXED - lo) * (code - floor) + span / 2) / span);
}

/* Full-range (178..2047) curve mapping 2..600 nits across the full KTZ8866 scale
 * when piano-backlight-full-range=1 and no battery thermal cap is active. */
static inline uint16_t pa_full_code(uint32_t nits_fixed)
{
    const uint16_t sdr = pa_sdr_code(nits_fixed);
    if (sdr <= PA_SDR_MIN_CODE) return PA_SDR_MIN_CODE;
    if (sdr >= PA_SDR_MAX_CODE) return PA_HBM_MAX_CODE;
    const uint32_t sdr_span = PA_SDR_MAX_CODE - PA_SDR_MIN_CODE;
    const uint32_t full_span = PA_HBM_MAX_CODE - PA_SDR_MIN_CODE;
    return (uint16_t)(PA_SDR_MIN_CODE +
                      ((uint64_t)(sdr - PA_SDR_MIN_CODE) * full_span + sdr_span / 2) / sdr_span);
}

static inline uint32_t pa_full_fixed_for_code(uint16_t code)
{
    if (code <= PA_SDR_MIN_CODE) return pa_sdr_fixed_for_code(PA_SDR_MIN_CODE);
    if (code >= PA_HBM_MAX_CODE) return PA_SDR_MAX_FIXED;
    const uint32_t sdr_span = PA_SDR_MAX_CODE - PA_SDR_MIN_CODE;
    const uint32_t full_span = PA_HBM_MAX_CODE - PA_SDR_MIN_CODE;
    const uint16_t sdr = (uint16_t)(PA_SDR_MIN_CODE +
                                    ((uint64_t)(code - PA_SDR_MIN_CODE) * sdr_span + full_span / 2) / full_span);
    return pa_sdr_fixed_for_code(sdr);
}

static inline uint32_t pa_full_floor_fixed(uint16_t floor)
{
    const uint64_t milli = ((uint64_t)pa_full_fixed_for_code(floor) * 1000 + 65535) >> 16;
    return (uint32_t)((milli << 16) / 1000);
}

static inline uint32_t pa_full_linear_fixed(uint16_t floor, uint16_t code)
{
    const uint32_t lo = pa_full_floor_fixed(floor), span = PA_HBM_MAX_CODE - floor;
    if (code <= floor) return lo;
    if (code >= PA_HBM_MAX_CODE) return PA_SDR_MAX_FIXED;
    return lo + (uint32_t)(((uint64_t)(PA_SDR_MAX_FIXED - lo) * (code - floor) + span / 2) / span);
}

static inline uint32_t pa_sdr_permille(uint16_t code)
{
    return (code * 1000u + 1023) / 2047;
}

#endif
