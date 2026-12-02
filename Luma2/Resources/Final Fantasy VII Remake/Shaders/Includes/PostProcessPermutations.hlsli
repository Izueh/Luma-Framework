// Permutation defines per original CRC32. The target system defines _<CRC32> for the shader it replaces.
// "FPostProcessDevicemapPS000" (Copy, 0xCE8BE332) is left out as it is not replaced.
//
// The *_SLOT and *_SAMPLER defines pin what the split entry points would otherwise shift (see "PostProcessDevicemap.hlsli").

#if defined(_22EDFED3)
  // FPostProcessDevicemapPS100 (SDR_sRGB, Scale0, Base)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
#elif defined(_F68D39B5)
  // FPostProcessDevicemapPS101 (SDR_sRGB, Scale0, LUT)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_3BF82F3A)
  // FPostProcessDevicemapPS1010 (SDR_sRGB, Scale0, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_1BC0E07A)
  // FPostProcessDevicemapPS1011 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_0AA5EBF4)
  // FPostProcessDevicemapPS1012 (SDR_sRGB, Scale0, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_803889E8)
  // FPostProcessDevicemapPS1013 (SDR_sRGB, Scale0, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_FC935300)
  // FPostProcessDevicemapPS1014 (SDR_sRGB, Scale0, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_653C53B4)
  // FPostProcessDevicemapPS1015 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_A7FA6FCB)
  // FPostProcessDevicemapPS1016 (SDR_sRGB, Scale0, Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_506D5998)
  // FPostProcessDevicemapPS1017 (SDR_sRGB, Scale0, LUT_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_4136120B)
  // FPostProcessDevicemapPS1018 (SDR_sRGB, Scale0, CompositeNDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
#elif defined(_2E994D27)
  // FPostProcessDevicemapPS1019 (SDR_sRGB, Scale0, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_0A5E8BF1)
  // FPostProcessDevicemapPS102 (SDR_sRGB, Scale0, CompositeNDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_4A75818B)
  // FPostProcessDevicemapPS1020 (SDR_sRGB, Scale0, CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_66162229)
  // FPostProcessDevicemapPS1021 (SDR_sRGB, Scale0, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_0B09153C)
  // FPostProcessDevicemapPS1022 (SDR_sRGB, Scale0, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_EBAC4F16)
  // FPostProcessDevicemapPS1023 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_DED83B36)
  // FPostProcessDevicemapPS1024 (SDR_sRGB, Scale0, CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_5C2D3A71)
  // FPostProcessDevicemapPS1025 (SDR_sRGB, Scale0, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_A2883C86)
  // FPostProcessDevicemapPS1026 (SDR_sRGB, Scale0, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_0B8AF9FA)
  // FPostProcessDevicemapPS1027 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_935825DC)
  // FPostProcessDevicemapPS1028 (SDR_sRGB, Scale0, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_26DB342A)
  // FPostProcessDevicemapPS1029 (SDR_sRGB, Scale0, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_BBB9CE42)
  // FPostProcessDevicemapPS103 (SDR_sRGB, Scale0, LUT_CompositeNDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_91CF3FBF)
  // FPostProcessDevicemapPS1030 (SDR_sRGB, Scale0, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_333AA496)
  // FPostProcessDevicemapPS1031 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_C9EF6202)
  // FPostProcessDevicemapPS104 (SDR_sRGB, Scale0, CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
  #define COMPOSITE_SDR_SLOT           3
  #define COMPOSITE_SDR_SAMPLER        2
#elif defined(_D96EF76D)
  // FPostProcessDevicemapPS105 (SDR_sRGB, Scale0, LUT_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_9D23A319)
  // FPostProcessDevicemapPS106 (SDR_sRGB, Scale0, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_3E13E6C4)
  // FPostProcessDevicemapPS107 (SDR_sRGB, Scale0, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_589C6078)
  // FPostProcessDevicemapPS108 (SDR_sRGB, Scale0, CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_51E2B894)
  // FPostProcessDevicemapPS109 (SDR_sRGB, Scale0, LUT_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_F5F1939E)
  // FPostProcessDevicemapPS110 (SDR_sRGB, Scale1, Base)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
#elif defined(_5A5E746B)
  // FPostProcessDevicemapPS111 (SDR_sRGB, Scale1, LUT)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_78EAF036)
  // FPostProcessDevicemapPS1110 (SDR_sRGB, Scale1, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_4CB52DDB)
  // FPostProcessDevicemapPS1111 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_CB9F1BD1)
  // FPostProcessDevicemapPS1112 (SDR_sRGB, Scale1, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_CD0070C8)
  // FPostProcessDevicemapPS1113 (SDR_sRGB, Scale1, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_7F4B2941)
  // FPostProcessDevicemapPS1114 (SDR_sRGB, Scale1, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_B71A3C4E)
  // FPostProcessDevicemapPS1115 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_BA8C0822)
  // FPostProcessDevicemapPS1116 (SDR_sRGB, Scale1, Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_42416C49)
  // FPostProcessDevicemapPS1117 (SDR_sRGB, Scale1, LUT_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_ED5CD47B)
  // FPostProcessDevicemapPS1118 (SDR_sRGB, Scale1, CompositeNDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
#elif defined(_0F62E1EA)
  // FPostProcessDevicemapPS1119 (SDR_sRGB, Scale1, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_168294F8)
  // FPostProcessDevicemapPS112 (SDR_sRGB, Scale1, CompositeNDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_D8866559)
  // FPostProcessDevicemapPS1120 (SDR_sRGB, Scale1, CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_EF5F8ED7)
  // FPostProcessDevicemapPS1121 (SDR_sRGB, Scale1, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_5E784781)
  // FPostProcessDevicemapPS1122 (SDR_sRGB, Scale1, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_0C2A3068)
  // FPostProcessDevicemapPS1123 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_CA4B6533)
  // FPostProcessDevicemapPS1124 (SDR_sRGB, Scale1, CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_C53B20C6)
  // FPostProcessDevicemapPS1125 (SDR_sRGB, Scale1, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_E9BD6E2B)
  // FPostProcessDevicemapPS1126 (SDR_sRGB, Scale1, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_EFEBE449)
  // FPostProcessDevicemapPS1127 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_5C2427F1)
  // FPostProcessDevicemapPS1128 (SDR_sRGB, Scale1, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_F146301A)
  // FPostProcessDevicemapPS1129 (SDR_sRGB, Scale1, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_74A80492)
  // FPostProcessDevicemapPS113 (SDR_sRGB, Scale1, LUT_CompositeNDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_EAC14245)
  // FPostProcessDevicemapPS1130 (SDR_sRGB, Scale1, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_D1F6CDF9)
  // FPostProcessDevicemapPS1131 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_A8F7144C)
  // FPostProcessDevicemapPS114 (SDR_sRGB, Scale1, CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
  #define COMPOSITE_SDR_SLOT           3
  #define COMPOSITE_SDR_SAMPLER        2
#elif defined(_28C86B11)
  // FPostProcessDevicemapPS115 (SDR_sRGB, Scale1, LUT_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_F4C0062E)
  // FPostProcessDevicemapPS116 (SDR_sRGB, Scale1, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_A66D6357)
  // FPostProcessDevicemapPS117 (SDR_sRGB, Scale1, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_219383E9)
  // FPostProcessDevicemapPS118 (SDR_sRGB, Scale1, CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_D01FA4C7)
  // FPostProcessDevicemapPS119 (SDR_sRGB, Scale1, LUT_CompositeHDR)
  #define ENCODE_INDEX                 1
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_94BEA9E6)
  // FPostProcessDevicemapPS200 (HDR_PQ, Scale0, Base)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_922A71D1)
  // FPostProcessDevicemapPS201 (HDR_PQ, Scale0, LUT)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_4DA16290)
  // FPostProcessDevicemapPS2010 (HDR_PQ, Scale0, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_459F8BAF)
  // FPostProcessDevicemapPS2011 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_5EB9ED65)
  // FPostProcessDevicemapPS2012 (HDR_PQ, Scale0, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_3B489929)
  // FPostProcessDevicemapPS2013 (HDR_PQ, Scale0, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_4DD0A2CB)
  // FPostProcessDevicemapPS2014 (HDR_PQ, Scale0, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_187EB932)
  // FPostProcessDevicemapPS2015 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_1FCE86B5)
  // FPostProcessDevicemapPS2016 (HDR_PQ, Scale0, Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_3A4D858E)
  // FPostProcessDevicemapPS2017 (HDR_PQ, Scale0, LUT_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_47C05DFB)
  // FPostProcessDevicemapPS2018 (HDR_PQ, Scale0, CompositeNDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_A8014C00)
  // FPostProcessDevicemapPS2019 (HDR_PQ, Scale0, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
#elif defined(_838F923A)
  // FPostProcessDevicemapPS202 (HDR_PQ, Scale0, CompositeNDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_87D806AB)
  // FPostProcessDevicemapPS2020 (HDR_PQ, Scale0, CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_6846FF90)
  // FPostProcessDevicemapPS2021 (HDR_PQ, Scale0, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_251B73F8)
  // FPostProcessDevicemapPS2022 (HDR_PQ, Scale0, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_82E3E55F)
  // FPostProcessDevicemapPS2023 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_A9777EA0)
  // FPostProcessDevicemapPS2024 (HDR_PQ, Scale0, CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_8D04181D)
  // FPostProcessDevicemapPS2025 (HDR_PQ, Scale0, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_F147B6D3)
  // FPostProcessDevicemapPS2026 (HDR_PQ, Scale0, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_C8561057)
  // FPostProcessDevicemapPS2027 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_1E3F8AE2)
  // FPostProcessDevicemapPS2028 (HDR_PQ, Scale0, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_F7226B70)
  // FPostProcessDevicemapPS2029 (HDR_PQ, Scale0, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A8EB118F)
  // FPostProcessDevicemapPS203 (HDR_PQ, Scale0, LUT_CompositeNDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_69A28D9A)
  // FPostProcessDevicemapPS2030 (HDR_PQ, Scale0, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_8303DB63)
  // FPostProcessDevicemapPS2031 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           9
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_9A52246E)
  // FPostProcessDevicemapPS204 (HDR_PQ, Scale0, CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_5CD12E67)
  // FPostProcessDevicemapPS205 (HDR_PQ, Scale0, LUT_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_76CA7376)
  // FPostProcessDevicemapPS206 (HDR_PQ, Scale0, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_759F5277)
  // FPostProcessDevicemapPS207 (HDR_PQ, Scale0, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_EF9ACF06)
  // FPostProcessDevicemapPS208 (HDR_PQ, Scale0, CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_D950DA01)
  // FPostProcessDevicemapPS209 (HDR_PQ, Scale0, LUT_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_502195BF)
  // FPostProcessDevicemapPS210 (HDR_PQ, Scale1, Base)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_E87D13A1)
  // FPostProcessDevicemapPS211 (HDR_PQ, Scale1, LUT)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_8D9C6339)
  // FPostProcessDevicemapPS2110 (HDR_PQ, Scale1, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_715FEB00)
  // FPostProcessDevicemapPS2111 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A32CE932)
  // FPostProcessDevicemapPS2112 (HDR_PQ, Scale1, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A843FD69)
  // FPostProcessDevicemapPS2113 (HDR_PQ, Scale1, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_722C3858)
  // FPostProcessDevicemapPS2114 (HDR_PQ, Scale1, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_10EAFB8D)
  // FPostProcessDevicemapPS2115 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_76CAB469)
  // FPostProcessDevicemapPS2116 (HDR_PQ, Scale1, Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_728B9F91)
  // FPostProcessDevicemapPS2117 (HDR_PQ, Scale1, LUT_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_93FAE2F0)
  // FPostProcessDevicemapPS2118 (HDR_PQ, Scale1, CompositeNDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_19033FA6)
  // FPostProcessDevicemapPS2119 (HDR_PQ, Scale1, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
#elif defined(_A9DFFFE4)
  // FPostProcessDevicemapPS212 (HDR_PQ, Scale1, CompositeNDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_B6F94FAD)
  // FPostProcessDevicemapPS2120 (HDR_PQ, Scale1, CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_43B8D70E)
  // FPostProcessDevicemapPS2121 (HDR_PQ, Scale1, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_2116C29B)
  // FPostProcessDevicemapPS2122 (HDR_PQ, Scale1, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_337C310F)
  // FPostProcessDevicemapPS2123 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_A07DB0AD)
  // FPostProcessDevicemapPS2124 (HDR_PQ, Scale1, CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_77A9A297)
  // FPostProcessDevicemapPS2125 (HDR_PQ, Scale1, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_82A1F44E)
  // FPostProcessDevicemapPS2126 (HDR_PQ, Scale1, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_C33D2B20)
  // FPostProcessDevicemapPS2127 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_8B55276C)
  // FPostProcessDevicemapPS2128 (HDR_PQ, Scale1, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_29D6493D)
  // FPostProcessDevicemapPS2129 (HDR_PQ, Scale1, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A019211A)
  // FPostProcessDevicemapPS213 (HDR_PQ, Scale1, LUT_CompositeNDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_EECBDAB7)
  // FPostProcessDevicemapPS2130 (HDR_PQ, Scale1, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_E0B33B9B)
  // FPostProcessDevicemapPS2131 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           9
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_FEE33D2B)
  // FPostProcessDevicemapPS214 (HDR_PQ, Scale1, CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_E89E4840)
  // FPostProcessDevicemapPS215 (HDR_PQ, Scale1, LUT_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_2BD045D7)
  // FPostProcessDevicemapPS216 (HDR_PQ, Scale1, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_07798BEF)
  // FPostProcessDevicemapPS217 (HDR_PQ, Scale1, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_1A74E7EB)
  // FPostProcessDevicemapPS218 (HDR_PQ, Scale1, CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_43BB0DCE)
  // FPostProcessDevicemapPS219 (HDR_PQ, Scale1, LUT_CompositeHDR)
  #define ENCODE_INDEX                 2
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_B2C31245)
  // FPostProcessDevicemapPS300 (SDR_Linear, Scale0, Base)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
#elif defined(_11C753E3)
  // FPostProcessDevicemapPS301 (SDR_Linear, Scale0, LUT)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_2B02FF94)
  // FPostProcessDevicemapPS3010 (SDR_Linear, Scale0, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_7BA10596)
  // FPostProcessDevicemapPS3011 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_FC426C15)
  // FPostProcessDevicemapPS3012 (SDR_Linear, Scale0, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_16D03032)
  // FPostProcessDevicemapPS3013 (SDR_Linear, Scale0, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_24D6467C)
  // FPostProcessDevicemapPS3014 (SDR_Linear, Scale0, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_2914C7C9)
  // FPostProcessDevicemapPS3015 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_41BE8CA3)
  // FPostProcessDevicemapPS3016 (SDR_Linear, Scale0, Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_E2E4A7CB)
  // FPostProcessDevicemapPS3017 (SDR_Linear, Scale0, LUT_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_B379C9CD)
  // FPostProcessDevicemapPS3018 (SDR_Linear, Scale0, CompositeNDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
#elif defined(_9403D527)
  // FPostProcessDevicemapPS3019 (SDR_Linear, Scale0, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_2F5AEDC0)
  // FPostProcessDevicemapPS302 (SDR_Linear, Scale0, CompositeNDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_B6FB310B)
  // FPostProcessDevicemapPS3020 (SDR_Linear, Scale0, CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_D001395A)
  // FPostProcessDevicemapPS3021 (SDR_Linear, Scale0, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_DBA170A9)
  // FPostProcessDevicemapPS3022 (SDR_Linear, Scale0, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_AC09D13D)
  // FPostProcessDevicemapPS3023 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_9A1FC827)
  // FPostProcessDevicemapPS3024 (SDR_Linear, Scale0, CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_64636FA7)
  // FPostProcessDevicemapPS3025 (SDR_Linear, Scale0, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_694D6CED)
  // FPostProcessDevicemapPS3026 (SDR_Linear, Scale0, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A259A80A)
  // FPostProcessDevicemapPS3027 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_9E942042)
  // FPostProcessDevicemapPS3028 (SDR_Linear, Scale0, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_DD2C8C52)
  // FPostProcessDevicemapPS3029 (SDR_Linear, Scale0, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_B5354B2E)
  // FPostProcessDevicemapPS303 (SDR_Linear, Scale0, LUT_CompositeNDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_782CF1A4)
  // FPostProcessDevicemapPS3030 (SDR_Linear, Scale0, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_78F90BEF)
  // FPostProcessDevicemapPS3031 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_42C8B0BE)
  // FPostProcessDevicemapPS304 (SDR_Linear, Scale0, CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
  #define COMPOSITE_SDR_SLOT           3
  #define COMPOSITE_SDR_SAMPLER        2
#elif defined(_A043F662)
  // FPostProcessDevicemapPS305 (SDR_Linear, Scale0, LUT_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_38E175C7)
  // FPostProcessDevicemapPS306 (SDR_Linear, Scale0, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_764ABE40)
  // FPostProcessDevicemapPS307 (SDR_Linear, Scale0, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_DD60D33B)
  // FPostProcessDevicemapPS308 (SDR_Linear, Scale0, CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_DA59323C)
  // FPostProcessDevicemapPS309 (SDR_Linear, Scale0, LUT_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_F5B7CB0A)
  // FPostProcessDevicemapPS310 (SDR_Linear, Scale1, Base)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
#elif defined(_FB0F4B5F)
  // FPostProcessDevicemapPS311 (SDR_Linear, Scale1, LUT)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_1F76E6F3)
  // FPostProcessDevicemapPS3110 (SDR_Linear, Scale1, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_C461C518)
  // FPostProcessDevicemapPS3111 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_F9234065)
  // FPostProcessDevicemapPS3112 (SDR_Linear, Scale1, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_D0FC5AF9)
  // FPostProcessDevicemapPS3113 (SDR_Linear, Scale1, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_C0F4062B)
  // FPostProcessDevicemapPS3114 (SDR_Linear, Scale1, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_E6C2802D)
  // FPostProcessDevicemapPS3115 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_23647E93)
  // FPostProcessDevicemapPS3116 (SDR_Linear, Scale1, Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_27E6FE69)
  // FPostProcessDevicemapPS3117 (SDR_Linear, Scale1, LUT_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_C61BCEC6)
  // FPostProcessDevicemapPS3118 (SDR_Linear, Scale1, CompositeNDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
#elif defined(_699BE99C)
  // FPostProcessDevicemapPS3119 (SDR_Linear, Scale1, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_616B3465)
  // FPostProcessDevicemapPS312 (SDR_Linear, Scale1, CompositeNDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_D081B19E)
  // FPostProcessDevicemapPS3120 (SDR_Linear, Scale1, CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_1143190C)
  // FPostProcessDevicemapPS3121 (SDR_Linear, Scale1, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_4C2FAE5A)
  // FPostProcessDevicemapPS3122 (SDR_Linear, Scale1, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_6389CCF4)
  // FPostProcessDevicemapPS3123 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_0D58E5FB)
  // FPostProcessDevicemapPS3124 (SDR_Linear, Scale1, CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_F7680C8E)
  // FPostProcessDevicemapPS3125 (SDR_Linear, Scale1, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_22EE2736)
  // FPostProcessDevicemapPS3126 (SDR_Linear, Scale1, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_2DBCFA93)
  // FPostProcessDevicemapPS3127 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_278F42FA)
  // FPostProcessDevicemapPS3128 (SDR_Linear, Scale1, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_CA560236)
  // FPostProcessDevicemapPS3129 (SDR_Linear, Scale1, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_F97D95EF)
  // FPostProcessDevicemapPS313 (SDR_Linear, Scale1, LUT_CompositeNDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_EE7E47F5)
  // FPostProcessDevicemapPS3130 (SDR_Linear, Scale1, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_3D3F55A5)
  // FPostProcessDevicemapPS3131 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_9BDFB768)
  // FPostProcessDevicemapPS314 (SDR_Linear, Scale1, CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     2
  #define LDR_SAMPLER                  1
  #define COMPOSITE_SDR_SLOT           3
  #define COMPOSITE_SDR_SAMPLER        2
#elif defined(_510614E8)
  // FPostProcessDevicemapPS315 (SDR_Linear, Scale1, LUT_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_B97841AE)
  // FPostProcessDevicemapPS316 (SDR_Linear, Scale1, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_2BB31D3D)
  // FPostProcessDevicemapPS317 (SDR_Linear, Scale1, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_894FA448)
  // FPostProcessDevicemapPS318 (SDR_Linear, Scale1, CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_41AAAE9C)
  // FPostProcessDevicemapPS319 (SDR_Linear, Scale1, LUT_CompositeHDR)
  #define ENCODE_INDEX                 3
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_29B5A972)
  // FPostProcessDevicemapPS400 (HDR_Nits, Scale0, Base)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_0BFD9083)
  // FPostProcessDevicemapPS401 (HDR_Nits, Scale0, LUT)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_9EB5758E)
  // FPostProcessDevicemapPS4010 (HDR_Nits, Scale0, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_684CB7EC)
  // FPostProcessDevicemapPS4011 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_27D4812D)
  // FPostProcessDevicemapPS4012 (HDR_Nits, Scale0, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_B2C8EF0D)
  // FPostProcessDevicemapPS4013 (HDR_Nits, Scale0, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_456E122F)
  // FPostProcessDevicemapPS4014 (HDR_Nits, Scale0, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_225F22EF)
  // FPostProcessDevicemapPS4015 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_8394893B)
  // FPostProcessDevicemapPS4016 (HDR_Nits, Scale0, Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_917B4BA2)
  // FPostProcessDevicemapPS4017 (HDR_Nits, Scale0, LUT_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_C40DEC2E)
  // FPostProcessDevicemapPS4018 (HDR_Nits, Scale0, CompositeNDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_4AE1AB70)
  // FPostProcessDevicemapPS4019 (HDR_Nits, Scale0, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
#elif defined(_BC194CAF)
  // FPostProcessDevicemapPS402 (HDR_Nits, Scale0, CompositeNDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_69F1D362)
  // FPostProcessDevicemapPS4020 (HDR_Nits, Scale0, CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_74291E09)
  // FPostProcessDevicemapPS4021 (HDR_Nits, Scale0, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_CDD3C620)
  // FPostProcessDevicemapPS4022 (HDR_Nits, Scale0, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_A90B53BD)
  // FPostProcessDevicemapPS4023 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_8064D7D8)
  // FPostProcessDevicemapPS4024 (HDR_Nits, Scale0, CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_72D6349F)
  // FPostProcessDevicemapPS4025 (HDR_Nits, Scale0, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_CC07ACFE)
  // FPostProcessDevicemapPS4026 (HDR_Nits, Scale0, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_A78D5798)
  // FPostProcessDevicemapPS4027 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_631E06BB)
  // FPostProcessDevicemapPS4028 (HDR_Nits, Scale0, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_DC005ECB)
  // FPostProcessDevicemapPS4029 (HDR_Nits, Scale0, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_013E96B0)
  // FPostProcessDevicemapPS403 (HDR_Nits, Scale0, LUT_CompositeNDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_AFA9BDB8)
  // FPostProcessDevicemapPS4030 (HDR_Nits, Scale0, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_79E8AA19)
  // FPostProcessDevicemapPS4031 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           9
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_9F50CEF1)
  // FPostProcessDevicemapPS404 (HDR_Nits, Scale0, CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_F898C1BE)
  // FPostProcessDevicemapPS405 (HDR_Nits, Scale0, LUT_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_E9B62F06)
  // FPostProcessDevicemapPS406 (HDR_Nits, Scale0, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_DBEE82CF)
  // FPostProcessDevicemapPS407 (HDR_Nits, Scale0, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_9B4C5DEE)
  // FPostProcessDevicemapPS408 (HDR_Nits, Scale0, CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_DB53895F)
  // FPostProcessDevicemapPS409 (HDR_Nits, Scale0, LUT_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  0
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_EC43FFCE)
  // FPostProcessDevicemapPS410 (HDR_Nits, Scale1, Base)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
#elif defined(_FAFB783D)
  // FPostProcessDevicemapPS411 (HDR_Nits, Scale1, LUT)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_1DC704CF)
  // FPostProcessDevicemapPS4110 (HDR_Nits, Scale1, CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_09CC613F)
  // FPostProcessDevicemapPS4111 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_861195A8)
  // FPostProcessDevicemapPS4112 (HDR_Nits, Scale1, CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_37044D35)
  // FPostProcessDevicemapPS4113 (HDR_Nits, Scale1, LUT_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_8E3E2C0C)
  // FPostProcessDevicemapPS4114 (HDR_Nits, Scale1, CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_25FE58DF)
  // FPostProcessDevicemapPS4115 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_B891B86A)
  // FPostProcessDevicemapPS4116 (HDR_Nits, Scale1, Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
#elif defined(_055FF537)
  // FPostProcessDevicemapPS4117 (HDR_Nits, Scale1, LUT_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
#elif defined(_49529FD9)
  // FPostProcessDevicemapPS4118 (HDR_Nits, Scale1, CompositeNDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_41AE39B1)
  // FPostProcessDevicemapPS4119 (HDR_Nits, Scale1, LUT_CompositeNDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
#elif defined(_ACF0A265)
  // FPostProcessDevicemapPS412 (HDR_Nits, Scale1, CompositeNDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
#elif defined(_A24793E6)
  // FPostProcessDevicemapPS4120 (HDR_Nits, Scale1, CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_40B1E23B)
  // FPostProcessDevicemapPS4121 (HDR_Nits, Scale1, LUT_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_0A53DA70)
  // FPostProcessDevicemapPS4122 (HDR_Nits, Scale1, CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_111FCA9A)
  // FPostProcessDevicemapPS4123 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeSDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_4DDF0F44)
  // FPostProcessDevicemapPS4124 (HDR_Nits, Scale1, CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_B8BB5B42)
  // FPostProcessDevicemapPS4125 (HDR_Nits, Scale1, LUT_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_F468EE78)
  // FPostProcessDevicemapPS4126 (HDR_Nits, Scale1, CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_7C15C494)
  // FPostProcessDevicemapPS4127 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_2054EEAD)
  // FPostProcessDevicemapPS4128 (HDR_Nits, Scale1, CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           6
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_570E1029)
  // FPostProcessDevicemapPS4129 (HDR_Nits, Scale1, LUT_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        3
  #define COMPOSITE_HDR_SLOT           7
  #define COMPOSITE_HDR_SAMPLER        4
#elif defined(_14661F31)
  // FPostProcessDevicemapPS413 (HDR_Nits, Scale1, LUT_CompositeNDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
#elif defined(_16F3C991)
  // FPostProcessDevicemapPS4130 (HDR_Nits, Scale1, CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           8
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_C320F530)
  // FPostProcessDevicemapPS4131 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeSDR_CompositeHDR_Noise)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          1
  #define LDR_SLOT                     7
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           8
  #define COMPOSITE_SDR_SAMPLER        4
  #define COMPOSITE_HDR_SLOT           9
  #define COMPOSITE_HDR_SAMPLER        5
#elif defined(_904CB8F9)
  // FPostProcessDevicemapPS414 (HDR_Nits, Scale1, CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           4
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_D79FDD83)
  // FPostProcessDevicemapPS415 (HDR_Nits, Scale1, LUT_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_SDR_SLOT           5
  #define COMPOSITE_SDR_SAMPLER        3
#elif defined(_7D332869)
  // FPostProcessDevicemapPS416 (HDR_Nits, Scale1, CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     5
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           6
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_8FCD9D23)
  // FPostProcessDevicemapPS417 (HDR_Nits, Scale1, LUT_CompositeNDR_CompositeSDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  1
  #define CONFIGURATION_COMPOSITE_SDR  1
  #define CONFIGURATION_COMPOSITE_HDR  0
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     6
  #define LDR_SAMPLER                  3
  #define COMPOSITE_SDR_SLOT           7
  #define COMPOSITE_SDR_SAMPLER        4
#elif defined(_D8924EED)
  // FPostProcessDevicemapPS418 (HDR_Nits, Scale1, CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            0
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     3
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           4
  #define COMPOSITE_HDR_SAMPLER        3
#elif defined(_520E8B0E)
  // FPostProcessDevicemapPS419 (HDR_Nits, Scale1, LUT_CompositeHDR)
  #define ENCODE_INDEX                 4
  #define SCALE_INDEX                  1
  #define CONFIGURATION_LUT            1
  #define CONFIGURATION_COMPOSITE_NDR  0
  #define CONFIGURATION_COMPOSITE_SDR  0
  #define CONFIGURATION_COMPOSITE_HDR  1
  #define CONFIGURATION_NOISE          0
  #define LDR_SLOT                     4
  #define LDR_SAMPLER                  2
  #define COMPOSITE_HDR_SLOT           5
  #define COMPOSITE_HDR_SAMPLER        3
#else
  #error Unknown permutation hash: define _<CRC32> for a non Copy hash of the Devicemap shader
#endif
