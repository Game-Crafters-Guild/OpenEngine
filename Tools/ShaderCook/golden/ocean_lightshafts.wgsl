struct type_12 {
    member: mat4x4<f32>,
    member_1: vec4<f32>,
    member_2: vec4<f32>,
    member_3: vec4<f32>,
    member_4: vec4<f32>,
    member_5: vec4<f32>,
    member_6: vec4<f32>,
    member_7: vec4<f32>,
    member_8: vec4<f32>,
    member_9: array<vec4<f32>, 7>,
    member_10: vec4<f32>,
    member_11: vec4<f32>,
    member_12: array<vec4<f32>, 32>,
    member_13: vec4<f32>,
    member_14: array<vec4<f32>, 4>,
    member_15: vec4<f32>,
}

@group(0) @binding(1)
var<uniform> global: type_12;
@group(0) @binding(75)
var global_1: sampler;
@group(0) @binding(11)
var global_2: texture_2d_array<f32>;
@group(0) @binding(80)
var global_3: sampler;
@group(0) @binding(16)
var global_4: texture_2d_array<f32>;
@group(0) @binding(69)
var global_5: sampler;
@group(0) @binding(5)
var global_6: texture_2d_array<f32>;
@group(0) @binding(70)
var global_7: sampler;
@group(0) @binding(6)
var global_8: texture_2d_array<f32>;
@group(0) @binding(71)
var global_9: sampler;
@group(0) @binding(7)
var global_10: texture_2d_array<f32>;
@group(0) @binding(74)
var global_11: sampler;
@group(0) @binding(10)
var global_12: texture_2d_array<f32>;
@group(0) @binding(76)
var global_13: sampler;
@group(0) @binding(12)
var global_14: texture_2d_array<f32>;
@group(0) @binding(77)
var global_15: sampler;
@group(0) @binding(13)
var global_16: texture_2d_array<f32>;
@group(0) @binding(78)
var global_17: sampler;
@group(0) @binding(14)
var global_18: texture_2d_array<f32>;
@group(0) @binding(79)
var global_19: sampler;
@group(0) @binding(15)
var global_20: texture_2d_array<f32>;
@group(0) @binding(68)
var global_21: sampler;
@group(0) @binding(4)
var global_22: texture_2d_array<f32>;
@group(0) @binding(64)
var global_23: sampler;
@group(0) @binding(0)
var global_24: texture_2d<f32>;
var<private> global_25: vec2<f32>;
@group(0) @binding(66)
var global_26: sampler;
@group(0) @binding(2)
var global_27: texture_2d<f32>;
var<private> global_28: vec4<f32>;
@group(0) @binding(67)
var global_29: sampler;
@group(0) @binding(3)
var global_30: texture_2d<f32>;

fn function_() {
    var phi_942_: bool;
    var phi_952_: bool;
    var phi_1313_: bool;
    var phi_20285_: f32;
    var phi_20284_: i32;
    var phi_20012_: f32;
    var phi_20011_: i32;
    var phi_33365_: f32;
    var phi_20013_: i32;
    var phi_1721_: bool;
    var phi_20021_: vec4<f32>;
    var phi_20016_: bool;
    var phi_20020_: vec4<f32>;
    var phi_1335_: bool;
    var phi_20037_: f32;
    var phi_20036_: i32;
    var phi_33367_: f32;
    var local: f32;
    var local_1: f32;
    var phi_20039_: f32;
    var phi_1353_: bool;
    var phi_20041_: f32;
    var phi_20040_: i32;
    var phi_33368_: f32;
    var local_2: f32;
    var phi_20043_: f32;
    var phi_1371_: bool;
    var phi_20045_: f32;
    var phi_20044_: i32;
    var phi_33369_: f32;
    var local_3: f32;
    var phi_20047_: f32;
    var phi_1389_: bool;
    var phi_20049_: f32;
    var phi_20048_: i32;
    var phi_33370_: f32;
    var local_4: f32;
    var phi_20085_: f32;
    var local_5: bool;
    var phi_20050_: i32;
    var phi_2448_: bool;
    var phi_20058_: vec4<f32>;
    var phi_20053_: bool;
    var phi_20057_: vec4<f32>;
    var phi_1409_: bool;
    var phi_20092_: f32;
    var phi_20091_: i32;
    var phi_33404_: f32;
    var local_6: f32;
    var phi_20094_: f32;
    var phi_1427_: bool;
    var phi_20096_: f32;
    var phi_20095_: i32;
    var phi_33405_: f32;
    var local_7: f32;
    var phi_20098_: f32;
    var phi_1445_: bool;
    var phi_20100_: f32;
    var phi_20099_: i32;
    var phi_33406_: f32;
    var local_8: f32;
    var phi_20102_: f32;
    var phi_1463_: bool;
    var phi_20104_: f32;
    var phi_20103_: i32;
    var phi_33407_: f32;
    var local_9: f32;
    var phi_20106_: f32;
    var phi_20105_: f32;
    var phi_20286_: f32;
    var local_10: bool;
    var phi_3203_: bool;
    var phi_20772_: f32;
    var phi_20771_: i32;
    var phi_20288_: f32;
    var phi_20287_: i32;
    var phi_33408_: f32;
    var phi_20289_: i32;
    var phi_3611_: bool;
    var phi_20297_: vec4<f32>;
    var phi_20292_: bool;
    var phi_20296_: vec4<f32>;
    var phi_3225_: bool;
    var phi_20418_: f32;
    var phi_20417_: i32;
    var phi_33410_: f32;
    var local_11: f32;
    var local_12: f32;
    var phi_20420_: f32;
    var phi_3243_: bool;
    var phi_20422_: f32;
    var phi_20421_: i32;
    var phi_33411_: f32;
    var local_13: f32;
    var phi_20424_: f32;
    var phi_3261_: bool;
    var phi_20426_: f32;
    var phi_20425_: i32;
    var phi_33412_: f32;
    var local_14: f32;
    var phi_20428_: f32;
    var phi_3279_: bool;
    var phi_20430_: f32;
    var phi_20429_: i32;
    var phi_33413_: f32;
    var local_15: f32;
    var phi_20572_: f32;
    var local_16: bool;
    var phi_20431_: i32;
    var phi_4338_: bool;
    var phi_20439_: vec4<f32>;
    var phi_20434_: bool;
    var phi_20438_: vec4<f32>;
    var phi_3299_: bool;
    var phi_20579_: f32;
    var phi_20578_: i32;
    var phi_33447_: f32;
    var local_17: f32;
    var phi_20581_: f32;
    var phi_3317_: bool;
    var phi_20583_: f32;
    var phi_20582_: i32;
    var phi_33448_: f32;
    var local_18: f32;
    var phi_20585_: f32;
    var phi_3335_: bool;
    var phi_20587_: f32;
    var phi_20586_: i32;
    var phi_33449_: f32;
    var local_19: f32;
    var phi_20589_: f32;
    var phi_3353_: bool;
    var phi_20591_: f32;
    var phi_20590_: i32;
    var phi_33450_: f32;
    var local_20: f32;
    var phi_20593_: f32;
    var phi_20592_: f32;
    var phi_20773_: f32;
    var local_21: bool;
    var phi_5044_: bool;
    var phi_21471_: f32;
    var phi_21470_: i32;
    var phi_20775_: f32;
    var phi_20774_: i32;
    var phi_33451_: f32;
    var phi_20776_: i32;
    var phi_5452_: bool;
    var phi_20784_: vec4<f32>;
    var phi_20779_: bool;
    var phi_20783_: vec4<f32>;
    var phi_5066_: bool;
    var phi_21011_: f32;
    var phi_21010_: i32;
    var phi_33453_: f32;
    var local_22: f32;
    var local_23: f32;
    var phi_21013_: f32;
    var phi_5084_: bool;
    var phi_21015_: f32;
    var phi_21014_: i32;
    var phi_33454_: f32;
    var local_24: f32;
    var phi_21017_: f32;
    var phi_5102_: bool;
    var phi_21019_: f32;
    var phi_21018_: i32;
    var phi_33455_: f32;
    var local_25: f32;
    var phi_21021_: f32;
    var phi_5120_: bool;
    var phi_21023_: f32;
    var phi_21022_: i32;
    var phi_33456_: f32;
    var local_26: f32;
    var phi_21271_: f32;
    var local_27: bool;
    var phi_21024_: i32;
    var phi_6179_: bool;
    var phi_21032_: vec4<f32>;
    var phi_21027_: bool;
    var phi_21031_: vec4<f32>;
    var phi_5140_: bool;
    var phi_21278_: f32;
    var phi_21277_: i32;
    var phi_33490_: f32;
    var local_28: f32;
    var phi_21280_: f32;
    var phi_5158_: bool;
    var phi_21282_: f32;
    var phi_21281_: i32;
    var phi_33491_: f32;
    var local_29: f32;
    var phi_21284_: f32;
    var phi_5176_: bool;
    var phi_21286_: f32;
    var phi_21285_: i32;
    var phi_33492_: f32;
    var local_30: f32;
    var phi_21288_: f32;
    var phi_5194_: bool;
    var phi_21290_: f32;
    var phi_21289_: i32;
    var phi_33493_: f32;
    var local_31: f32;
    var phi_21292_: f32;
    var phi_21291_: f32;
    var phi_21472_: f32;
    var local_32: bool;
    var phi_6885_: bool;
    var phi_22382_: f32;
    var phi_22381_: i32;
    var phi_21474_: f32;
    var phi_21473_: i32;
    var phi_33494_: f32;
    var phi_21475_: i32;
    var phi_7293_: bool;
    var phi_21483_: vec4<f32>;
    var phi_21478_: bool;
    var phi_21482_: vec4<f32>;
    var phi_6907_: bool;
    var phi_21816_: f32;
    var phi_21815_: i32;
    var phi_33496_: f32;
    var local_33: f32;
    var local_34: f32;
    var phi_21818_: f32;
    var phi_6925_: bool;
    var phi_21820_: f32;
    var phi_21819_: i32;
    var phi_33497_: f32;
    var local_35: f32;
    var phi_21822_: f32;
    var phi_6943_: bool;
    var phi_21824_: f32;
    var phi_21823_: i32;
    var phi_33498_: f32;
    var local_36: f32;
    var phi_21826_: f32;
    var phi_6961_: bool;
    var phi_21828_: f32;
    var phi_21827_: i32;
    var phi_33499_: f32;
    var local_37: f32;
    var phi_22182_: f32;
    var local_38: bool;
    var phi_21829_: i32;
    var phi_8020_: bool;
    var phi_21837_: vec4<f32>;
    var phi_21832_: bool;
    var phi_21836_: vec4<f32>;
    var phi_6981_: bool;
    var phi_22189_: f32;
    var phi_22188_: i32;
    var phi_33533_: f32;
    var local_39: f32;
    var phi_22191_: f32;
    var phi_6999_: bool;
    var phi_22193_: f32;
    var phi_22192_: i32;
    var phi_33534_: f32;
    var local_40: f32;
    var phi_22195_: f32;
    var phi_7017_: bool;
    var phi_22197_: f32;
    var phi_22196_: i32;
    var phi_33535_: f32;
    var local_41: f32;
    var phi_22199_: f32;
    var phi_7035_: bool;
    var phi_22201_: f32;
    var phi_22200_: i32;
    var phi_33536_: f32;
    var local_42: f32;
    var phi_22203_: f32;
    var phi_22202_: f32;
    var phi_22383_: f32;
    var local_43: bool;
    var phi_8726_: bool;
    var phi_23505_: f32;
    var phi_23504_: i32;
    var phi_22385_: f32;
    var phi_22384_: i32;
    var phi_33537_: f32;
    var phi_22386_: i32;
    var phi_9134_: bool;
    var phi_22394_: vec4<f32>;
    var phi_22389_: bool;
    var phi_22393_: vec4<f32>;
    var phi_8748_: bool;
    var phi_22833_: f32;
    var phi_22832_: i32;
    var phi_33539_: f32;
    var local_44: f32;
    var local_45: f32;
    var phi_22835_: f32;
    var phi_8766_: bool;
    var phi_22837_: f32;
    var phi_22836_: i32;
    var phi_33540_: f32;
    var local_46: f32;
    var phi_22839_: f32;
    var phi_8784_: bool;
    var phi_22841_: f32;
    var phi_22840_: i32;
    var phi_33541_: f32;
    var local_47: f32;
    var phi_22843_: f32;
    var phi_8802_: bool;
    var phi_22845_: f32;
    var phi_22844_: i32;
    var phi_33542_: f32;
    var local_48: f32;
    var phi_23305_: f32;
    var local_49: bool;
    var phi_22846_: i32;
    var phi_9861_: bool;
    var phi_22854_: vec4<f32>;
    var phi_22849_: bool;
    var phi_22853_: vec4<f32>;
    var phi_8822_: bool;
    var phi_23312_: f32;
    var phi_23311_: i32;
    var phi_33576_: f32;
    var local_50: f32;
    var phi_23314_: f32;
    var phi_8840_: bool;
    var phi_23316_: f32;
    var phi_23315_: i32;
    var phi_33577_: f32;
    var local_51: f32;
    var phi_23318_: f32;
    var phi_8858_: bool;
    var phi_23320_: f32;
    var phi_23319_: i32;
    var phi_33578_: f32;
    var local_52: f32;
    var phi_23322_: f32;
    var phi_8876_: bool;
    var phi_23324_: f32;
    var phi_23323_: i32;
    var phi_33579_: f32;
    var local_53: f32;
    var phi_23326_: f32;
    var phi_23325_: f32;
    var phi_23506_: f32;
    var local_54: bool;
    var phi_10567_: bool;
    var phi_24840_: f32;
    var phi_24839_: i32;
    var phi_23508_: f32;
    var phi_23507_: i32;
    var phi_33580_: f32;
    var phi_23509_: i32;
    var phi_10975_: bool;
    var phi_23517_: vec4<f32>;
    var phi_23512_: bool;
    var phi_23516_: vec4<f32>;
    var phi_10589_: bool;
    var phi_24062_: f32;
    var phi_24061_: i32;
    var phi_33582_: f32;
    var local_55: f32;
    var local_56: f32;
    var phi_24064_: f32;
    var phi_10607_: bool;
    var phi_24066_: f32;
    var phi_24065_: i32;
    var phi_33583_: f32;
    var local_57: f32;
    var phi_24068_: f32;
    var phi_10625_: bool;
    var phi_24070_: f32;
    var phi_24069_: i32;
    var phi_33584_: f32;
    var local_58: f32;
    var phi_24072_: f32;
    var phi_10643_: bool;
    var phi_24074_: f32;
    var phi_24073_: i32;
    var phi_33585_: f32;
    var local_59: f32;
    var phi_24640_: f32;
    var local_60: bool;
    var phi_24075_: i32;
    var phi_11702_: bool;
    var phi_24083_: vec4<f32>;
    var phi_24078_: bool;
    var phi_24082_: vec4<f32>;
    var phi_10663_: bool;
    var phi_24647_: f32;
    var phi_24646_: i32;
    var phi_33619_: f32;
    var local_61: f32;
    var phi_24649_: f32;
    var phi_10681_: bool;
    var phi_24651_: f32;
    var phi_24650_: i32;
    var phi_33620_: f32;
    var local_62: f32;
    var phi_24653_: f32;
    var phi_10699_: bool;
    var phi_24655_: f32;
    var phi_24654_: i32;
    var phi_33621_: f32;
    var local_63: f32;
    var phi_24657_: f32;
    var phi_10717_: bool;
    var phi_24659_: f32;
    var phi_24658_: i32;
    var phi_33622_: f32;
    var local_64: f32;
    var phi_24661_: f32;
    var phi_24660_: f32;
    var phi_24841_: f32;
    var local_65: bool;
    var phi_12457_: bool;
    var phi_26387_: f32;
    var phi_26386_: i32;
    var phi_24843_: f32;
    var phi_24842_: i32;
    var phi_33623_: f32;
    var phi_24844_: i32;
    var phi_12865_: bool;
    var phi_24852_: vec4<f32>;
    var phi_24847_: bool;
    var phi_24851_: vec4<f32>;
    var phi_12479_: bool;
    var phi_25503_: f32;
    var phi_25502_: i32;
    var phi_33625_: f32;
    var local_66: f32;
    var local_67: f32;
    var phi_25505_: f32;
    var phi_12497_: bool;
    var phi_25507_: f32;
    var phi_25506_: i32;
    var phi_33626_: f32;
    var local_68: f32;
    var phi_25509_: f32;
    var phi_12515_: bool;
    var phi_25511_: f32;
    var phi_25510_: i32;
    var phi_33627_: f32;
    var local_69: f32;
    var phi_25513_: f32;
    var phi_12533_: bool;
    var phi_25515_: f32;
    var phi_25514_: i32;
    var phi_33628_: f32;
    var local_70: f32;
    var phi_26187_: f32;
    var local_71: bool;
    var phi_25516_: i32;
    var phi_13592_: bool;
    var phi_25524_: vec4<f32>;
    var phi_25519_: bool;
    var phi_25523_: vec4<f32>;
    var phi_12553_: bool;
    var phi_26194_: f32;
    var phi_26193_: i32;
    var phi_33662_: f32;
    var local_72: f32;
    var phi_26196_: f32;
    var phi_12571_: bool;
    var phi_26198_: f32;
    var phi_26197_: i32;
    var phi_33663_: f32;
    var local_73: f32;
    var phi_26200_: f32;
    var phi_12589_: bool;
    var phi_26202_: f32;
    var phi_26201_: i32;
    var phi_33664_: f32;
    var local_74: f32;
    var phi_26204_: f32;
    var phi_12607_: bool;
    var phi_26206_: f32;
    var phi_26205_: i32;
    var phi_33665_: f32;
    var local_75: f32;
    var phi_26208_: f32;
    var phi_26207_: f32;
    var phi_26388_: f32;
    var local_76: bool;
    var phi_14298_: bool;
    var phi_28146_: f32;
    var phi_28145_: i32;
    var phi_26390_: f32;
    var phi_26389_: i32;
    var phi_33666_: f32;
    var phi_26391_: i32;
    var phi_14706_: bool;
    var phi_26399_: vec4<f32>;
    var phi_26394_: bool;
    var phi_26398_: vec4<f32>;
    var phi_14320_: bool;
    var phi_27156_: f32;
    var phi_27155_: i32;
    var phi_33668_: f32;
    var local_77: f32;
    var local_78: f32;
    var phi_27158_: f32;
    var phi_14338_: bool;
    var phi_27160_: f32;
    var phi_27159_: i32;
    var phi_33669_: f32;
    var local_79: f32;
    var phi_27162_: f32;
    var phi_14356_: bool;
    var phi_27164_: f32;
    var phi_27163_: i32;
    var phi_33670_: f32;
    var local_80: f32;
    var phi_27166_: f32;
    var phi_14374_: bool;
    var phi_27168_: f32;
    var phi_27167_: i32;
    var phi_33671_: f32;
    var local_81: f32;
    var phi_27946_: f32;
    var local_82: bool;
    var phi_27169_: i32;
    var phi_15433_: bool;
    var phi_27177_: vec4<f32>;
    var phi_27172_: bool;
    var phi_27176_: vec4<f32>;
    var phi_14394_: bool;
    var phi_27953_: f32;
    var phi_27952_: i32;
    var phi_33705_: f32;
    var local_83: f32;
    var phi_27955_: f32;
    var phi_14412_: bool;
    var phi_27957_: f32;
    var phi_27956_: i32;
    var phi_33706_: f32;
    var local_84: f32;
    var phi_27959_: f32;
    var phi_14430_: bool;
    var phi_27961_: f32;
    var phi_27960_: i32;
    var phi_33707_: f32;
    var local_85: f32;
    var phi_27963_: f32;
    var phi_14448_: bool;
    var phi_27965_: f32;
    var phi_27964_: i32;
    var phi_33708_: f32;
    var local_86: f32;
    var phi_27967_: f32;
    var phi_27966_: f32;
    var phi_28147_: f32;
    var local_87: bool;
    var phi_16139_: bool;
    var phi_30117_: f32;
    var phi_30116_: i32;
    var phi_28149_: f32;
    var phi_28148_: i32;
    var phi_33709_: f32;
    var phi_28150_: i32;
    var phi_16547_: bool;
    var phi_28158_: vec4<f32>;
    var phi_28153_: bool;
    var phi_28157_: vec4<f32>;
    var phi_16161_: bool;
    var phi_29021_: f32;
    var phi_29020_: i32;
    var phi_33711_: f32;
    var local_88: f32;
    var local_89: f32;
    var phi_29023_: f32;
    var phi_16179_: bool;
    var phi_29025_: f32;
    var phi_29024_: i32;
    var phi_33712_: f32;
    var local_90: f32;
    var phi_29027_: f32;
    var phi_16197_: bool;
    var phi_29029_: f32;
    var phi_29028_: i32;
    var phi_33713_: f32;
    var local_91: f32;
    var phi_29031_: f32;
    var phi_16215_: bool;
    var phi_29033_: f32;
    var phi_29032_: i32;
    var phi_33714_: f32;
    var local_92: f32;
    var phi_29917_: f32;
    var local_93: bool;
    var phi_29034_: i32;
    var phi_17274_: bool;
    var phi_29042_: vec4<f32>;
    var phi_29037_: bool;
    var phi_29041_: vec4<f32>;
    var phi_16235_: bool;
    var phi_29924_: f32;
    var phi_29923_: i32;
    var phi_33748_: f32;
    var local_94: f32;
    var phi_29926_: f32;
    var phi_16253_: bool;
    var phi_29928_: f32;
    var phi_29927_: i32;
    var phi_33749_: f32;
    var local_95: f32;
    var phi_29930_: f32;
    var phi_16271_: bool;
    var phi_29932_: f32;
    var phi_29931_: i32;
    var phi_33750_: f32;
    var local_96: f32;
    var phi_29934_: f32;
    var phi_16289_: bool;
    var phi_29936_: f32;
    var phi_29935_: i32;
    var phi_33751_: f32;
    var local_97: f32;
    var phi_29938_: f32;
    var phi_29937_: f32;
    var phi_30118_: f32;
    var local_98: bool;
    var phi_17980_: bool;
    var phi_32300_: f32;
    var phi_32299_: i32;
    var phi_30120_: f32;
    var phi_30119_: i32;
    var phi_33752_: f32;
    var phi_30121_: i32;
    var phi_18388_: bool;
    var phi_30129_: vec4<f32>;
    var phi_30124_: bool;
    var phi_30128_: vec4<f32>;
    var phi_18002_: bool;
    var phi_31098_: f32;
    var phi_31097_: i32;
    var phi_33754_: f32;
    var local_99: f32;
    var local_100: f32;
    var phi_31100_: f32;
    var phi_18020_: bool;
    var phi_31102_: f32;
    var phi_31101_: i32;
    var phi_33755_: f32;
    var local_101: f32;
    var phi_31104_: f32;
    var phi_18038_: bool;
    var phi_31106_: f32;
    var phi_31105_: i32;
    var phi_33756_: f32;
    var local_102: f32;
    var phi_31108_: f32;
    var phi_18056_: bool;
    var phi_31110_: f32;
    var phi_31109_: i32;
    var phi_33757_: f32;
    var local_103: f32;
    var phi_32100_: f32;
    var local_104: bool;
    var phi_31111_: i32;
    var phi_19115_: bool;
    var phi_31119_: vec4<f32>;
    var phi_31114_: bool;
    var phi_31118_: vec4<f32>;
    var phi_18076_: bool;
    var phi_32107_: f32;
    var phi_32106_: i32;
    var phi_33791_: f32;
    var local_105: f32;
    var phi_32109_: f32;
    var phi_18094_: bool;
    var phi_32111_: f32;
    var phi_32110_: i32;
    var phi_33792_: f32;
    var local_106: f32;
    var phi_32113_: f32;
    var phi_18112_: bool;
    var phi_32115_: f32;
    var phi_32114_: i32;
    var phi_33793_: f32;
    var local_107: f32;
    var phi_32117_: f32;
    var phi_18130_: bool;
    var phi_32119_: f32;
    var phi_32118_: i32;
    var phi_33794_: f32;
    var local_108: f32;
    var phi_32121_: f32;
    var phi_32120_: f32;
    var phi_32301_: f32;
    var phi_33364_: vec3<f32>;
    var local_109: f32;
    var local_110: f32;
    var local_111: f32;
    var local_112: bool;
    var local_113: f32;
    var local_114: f32;
    var local_115: f32;
    var local_116: bool;
    var local_117: f32;
    var local_118: f32;
    var local_119: f32;
    var local_120: bool;
    var local_121: f32;
    var local_122: f32;
    var local_123: f32;
    var local_124: bool;
    var local_125: f32;
    var local_126: f32;
    var local_127: f32;
    var local_128: bool;
    var local_129: f32;
    var local_130: f32;
    var local_131: f32;
    var local_132: bool;
    var local_133: f32;
    var local_134: f32;
    var local_135: f32;
    var local_136: bool;
    var local_137: f32;
    var local_138: f32;
    var local_139: f32;
    var local_140: bool;
    var local_141: f32;
    var local_142: f32;
    var local_143: f32;
    var local_144: bool;
    var local_145: f32;
    var local_146: f32;
    var local_147: f32;

    switch bitcast<i32>(0u) {
        default: {
            let _e101 = global_25;
            let _e102 = textureSample(global_24, global_23, _e101);
            let _e103 = _e102.xyz;
            let _e104 = textureSample(global_27, global_26, _e101);
            let _e115 = global.member;
            let _e116 = (_e115 * vec4<f32>(((_e101.x * 2f) - 1f), (((1f - _e101.y) * 2f) - 1f), _e104.x, 1f));
            let _e122 = (_e116.xyz / vec3(max(abs(_e116.w), 0.00001f)));
            let _e123 = dpdx(_e122);
            let _e124 = dpdy(_e122);
            let _e128 = global.member_4[0u];
            let _e129 = (_e122.y - _e128);
            let _e132 = global.member_4[2u];
            let _e134 = (_e129 > (0.08f - _e132));
            phi_942_ = _e134;
            if _e134 {
                let _e137 = global.member_6[1u];
                phi_942_ = (_e129 < (max(_e137, 0.001f) + _e132));
            }
            let _e142 = phi_942_;
            let _e145 = global.member_4[1u];
            let _e146 = (_e145 < 0.5f);
            phi_952_ = _e146;
            if !(_e146) {
                phi_952_ = (_e104.x <= 0f);
            }
            let _e150 = phi_952_;
            if (_e150 || !(_e142)) {
                global_28 = vec4<f32>(_e102.x, _e102.y, _e102.z, 1f);
                break;
            }
            let _e162 = (1f - smoothstep(0.28f, 0.72f, abs(normalize(cross(_e123, _e124)).y)));
            let _e164 = global.member_1;
            let _e167 = length((_e122 - _e164.xyz));
            let _e169 = global.member_3;
            let _e171 = normalize(_e169.xyz);
            let _e172 = _e122.xz;
            switch bitcast<i32>(0u) {
                default: {
                    let _e176 = global.member_7[0u];
                    let _e177 = (_e176 < 0.5f);
                    let _e178 = !(_e177);
                    phi_1313_ = _e177;
                    local_10 = _e178;
                    local_112 = _e177;
                    local_21 = _e178;
                    local_116 = _e177;
                    local_32 = _e178;
                    local_120 = _e177;
                    local_43 = _e178;
                    local_124 = _e177;
                    local_54 = _e178;
                    local_128 = _e177;
                    local_65 = _e178;
                    local_132 = _e177;
                    local_76 = _e178;
                    local_136 = _e177;
                    local_87 = _e178;
                    local_140 = _e177;
                    local_98 = _e178;
                    local_144 = _e177;
                    if _e178 {
                        let _e181 = global.member_7[1u];
                        phi_1313_ = (_e181 < 0.5f);
                    }
                    let _e184 = phi_1313_;
                    if _e184 {
                        let _e187 = global.member_11[0u];
                        phi_20285_ = _e128;
                        phi_20284_ = 0i;
                        loop {
                            let _e191 = phi_20285_;
                            let _e193 = phi_20284_;
                            local_111 = _e191;
                            if (_e193 < i32(min(_e187, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e195 = (_e193 * 2i);
                                let _e198 = global.member_12[_e195];
                                let _e202 = global.member_12[(_e195 + 1i)];
                                let _e203 = _e198.xy;
                                let _e209 = max(_e198.w, 0.001f);
                                let _e210 = (6.2831855f / _e209);
                                let _e219 = global.member_2[0u];
                                let _e234 = global.member_14[(_e193 / 4i)][(_e193 - (i32(floor((f32(_e193) / f32(4i)))) * 4i))];
                                phi_20285_ = (_e191 + (_e198.z * sin((((_e210 * dot((_e203 / vec2(max(length(_e203), 0.0001f))), _e172)) + (_e219 * (_e210 * (sqrt((1.56131f * _e209)) * _e202.y)))) + _e234))));
                                phi_20284_ = (_e193 + 1i);
                            }
                        }
                        let _e7130 = local_111;
                        phi_20286_ = _e7130;
                        break;
                    }
                    let _e243 = global.member_7[1u];
                    let _e245 = i32(min(_e243, 16f));
                    phi_20012_ = 0f;
                    phi_20011_ = 0i;
                    loop {
                        let _e247 = phi_20012_;
                        let _e249 = phi_20011_;
                        local = _e247;
                        local_109 = _e247;
                        local_110 = _e247;
                        if (_e249 < _e245) {
                            let _e253 = f32((1i << bitcast<u32>(_e249)));
                            let _e258 = (1f - smoothstep((_e253 * 15f), (_e253 * 30f), _e167));
                            if (_e258 <= 0f) {
                                phi_33365_ = _e247;
                                continue;
                            }
                            let _e260 = vec2((0.5f * _e253));
                            let _e263 = global.member_13;
                            let _e267 = ((_e172 / _e260) + fract((_e263.xy / _e260)));
                            let _e271 = vec3<f32>(_e267.x, _e267.y, f32(_e249));
                            let _e277 = textureSampleLevel(global_22, global_21, vec2<f32>(_e271.x, _e271.y), i32(_e271.z), 0f);
                            phi_33365_ = (_e247 + (_e277.y * _e258));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e282 = phi_33365_;
                            phi_20012_ = _e282;
                            phi_20011_ = (_e249 + 1i);
                        }
                    }
                    let _e286 = global.member_8[0u];
                    let _e289 = u32((max(_e286, 0f) + 0.5f));
                    let _e7127 = local_110;
                    phi_20105_ = _e7127;
                    if (_e289 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e292 = (_e289 == 0u);
                                local_5 = _e292;
                                if _e292 {
                                    phi_20020_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e295 = global.member_10[0u];
                                let _e298 = min(i32((_e295 + 0.5f)), 7i);
                                if (_e298 <= 0i) {
                                    phi_20020_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e300 = textureDimensions(global_2, 0i);
                                let _e303 = f32(vec2<i32>(_e300).x);
                                phi_20013_ = 0i;
                                loop {
                                    let _e305 = phi_20013_;
                                    phi_20021_ = vec4<f32>();
                                    phi_20016_ = false;
                                    if (_e305 < 7i) {
                                        if (_e305 >= _e298) {
                                            phi_20021_ = vec4<f32>();
                                            phi_20016_ = false;
                                            break;
                                        }
                                        let _e310 = global.member_9[_e305];
                                        let _e316 = ((_e172 - _e310.xy) / vec2((_e310.z * _e303)));
                                        let _e318 = all((_e316 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_1721_ = _e318;
                                        if _e318 {
                                            phi_1721_ = all((_e316 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e322 = phi_1721_;
                                        if _e322 {
                                            let _e326 = vec3<f32>(_e316.x, _e316.y, f32(_e305));
                                            let _e332 = textureSampleLevel(global_2, global_1, vec2<f32>(_e326.x, _e326.y), i32(_e326.z), 0f);
                                            phi_20021_ = clamp(_e332, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_20016_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_20013_ = (_e305 + 1i);
                                    }
                                }
                                let _e336 = phi_20021_;
                                let _e338 = phi_20016_;
                                phi_20020_ = _e336;
                                if _e338 {
                                    break;
                                }
                                let _e339 = (_e298 - 1i);
                                let _e342 = global.member_9[_e339];
                                let _e349 = clamp(((_e172 - _e342.xy) / vec2((_e342.z * _e303))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e353 = vec3<f32>(_e349.x, _e349.y, f32(_e339));
                                let _e359 = textureSampleLevel(global_2, global_1, vec2<f32>(_e353.x, _e353.y), i32(_e353.z), 0f);
                                phi_20020_ = clamp(_e359, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e362 = phi_20020_;
                        let _e364 = ((_e289 & 1u) != 0u);
                        phi_1335_ = _e364;
                        if _e364 {
                            phi_1335_ = (_e362.x > 0.0001f);
                        }
                        let _e368 = phi_1335_;
                        let _e7076 = local_109;
                        phi_20039_ = _e7076;
                        if _e368 {
                            phi_20037_ = 0f;
                            phi_20036_ = 0i;
                            loop {
                                let _e370 = phi_20037_;
                                let _e372 = phi_20036_;
                                local_1 = _e370;
                                if (_e372 < _e245) {
                                    let _e376 = f32((1i << bitcast<u32>(_e372)));
                                    let _e381 = (1f - smoothstep((_e376 * 15f), (_e376 * 30f), _e167));
                                    if (_e381 <= 0f) {
                                        phi_33367_ = _e370;
                                        continue;
                                    }
                                    let _e383 = vec2((0.5f * _e376));
                                    let _e386 = global.member_13;
                                    let _e390 = ((_e172 / _e383) + fract((_e386.xy / _e383)));
                                    let _e394 = vec3<f32>(_e390.x, _e390.y, f32(_e372));
                                    let _e400 = textureSampleLevel(global_6, global_5, vec2<f32>(_e394.x, _e394.y), i32(_e394.z), 0f);
                                    phi_33367_ = (_e370 + (_e400.y * _e381));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e405 = phi_33367_;
                                    phi_20037_ = _e405;
                                    phi_20036_ = (_e372 + 1i);
                                }
                            }
                            let _e409 = local;
                            let _e411 = local_1;
                            phi_20039_ = mix(_e409, _e411, _e362.x);
                        }
                        let _e414 = phi_20039_;
                        let _e416 = ((_e289 & 2u) != 0u);
                        phi_1353_ = _e416;
                        if _e416 {
                            phi_1353_ = (_e362.y > 0.0001f);
                        }
                        let _e420 = phi_1353_;
                        phi_20043_ = _e414;
                        if _e420 {
                            phi_20041_ = 0f;
                            phi_20040_ = 0i;
                            loop {
                                let _e422 = phi_20041_;
                                let _e424 = phi_20040_;
                                local_2 = _e422;
                                if (_e424 < _e245) {
                                    let _e428 = f32((1i << bitcast<u32>(_e424)));
                                    let _e433 = (1f - smoothstep((_e428 * 15f), (_e428 * 30f), _e167));
                                    if (_e433 <= 0f) {
                                        phi_33368_ = _e422;
                                        continue;
                                    }
                                    let _e435 = vec2((0.5f * _e428));
                                    let _e438 = global.member_13;
                                    let _e442 = ((_e172 / _e435) + fract((_e438.xy / _e435)));
                                    let _e446 = vec3<f32>(_e442.x, _e442.y, f32(_e424));
                                    let _e452 = textureSampleLevel(global_8, global_7, vec2<f32>(_e446.x, _e446.y), i32(_e446.z), 0f);
                                    phi_33368_ = (_e422 + (_e452.y * _e433));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e457 = phi_33368_;
                                    phi_20041_ = _e457;
                                    phi_20040_ = (_e424 + 1i);
                                }
                            }
                            let _e461 = local_2;
                            phi_20043_ = mix(_e414, _e461, _e362.y);
                        }
                        let _e464 = phi_20043_;
                        let _e466 = ((_e289 & 4u) != 0u);
                        phi_1371_ = _e466;
                        if _e466 {
                            phi_1371_ = (_e362.z > 0.0001f);
                        }
                        let _e470 = phi_1371_;
                        phi_20047_ = _e464;
                        if _e470 {
                            phi_20045_ = 0f;
                            phi_20044_ = 0i;
                            loop {
                                let _e472 = phi_20045_;
                                let _e474 = phi_20044_;
                                local_3 = _e472;
                                if (_e474 < _e245) {
                                    let _e478 = f32((1i << bitcast<u32>(_e474)));
                                    let _e483 = (1f - smoothstep((_e478 * 15f), (_e478 * 30f), _e167));
                                    if (_e483 <= 0f) {
                                        phi_33369_ = _e472;
                                        continue;
                                    }
                                    let _e485 = vec2((0.5f * _e478));
                                    let _e488 = global.member_13;
                                    let _e492 = ((_e172 / _e485) + fract((_e488.xy / _e485)));
                                    let _e496 = vec3<f32>(_e492.x, _e492.y, f32(_e474));
                                    let _e502 = textureSampleLevel(global_10, global_9, vec2<f32>(_e496.x, _e496.y), i32(_e496.z), 0f);
                                    phi_33369_ = (_e472 + (_e502.y * _e483));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e507 = phi_33369_;
                                    phi_20045_ = _e507;
                                    phi_20044_ = (_e474 + 1i);
                                }
                            }
                            let _e511 = local_3;
                            phi_20047_ = mix(_e464, _e511, _e362.z);
                        }
                        let _e514 = phi_20047_;
                        let _e516 = ((_e289 & 8u) != 0u);
                        phi_1389_ = _e516;
                        if _e516 {
                            phi_1389_ = (_e362.w > 0.0001f);
                        }
                        let _e520 = phi_1389_;
                        phi_20085_ = _e514;
                        if _e520 {
                            phi_20049_ = 0f;
                            phi_20048_ = 0i;
                            loop {
                                let _e522 = phi_20049_;
                                let _e524 = phi_20048_;
                                local_4 = _e522;
                                if (_e524 < _e245) {
                                    let _e528 = f32((1i << bitcast<u32>(_e524)));
                                    let _e533 = (1f - smoothstep((_e528 * 15f), (_e528 * 30f), _e167));
                                    if (_e533 <= 0f) {
                                        phi_33370_ = _e522;
                                        continue;
                                    }
                                    let _e535 = vec2((0.5f * _e528));
                                    let _e538 = global.member_13;
                                    let _e542 = ((_e172 / _e535) + fract((_e538.xy / _e535)));
                                    let _e546 = vec3<f32>(_e542.x, _e542.y, f32(_e524));
                                    let _e552 = textureSampleLevel(global_12, global_11, vec2<f32>(_e546.x, _e546.y), i32(_e546.z), 0f);
                                    phi_33370_ = (_e522 + (_e552.y * _e533));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e557 = phi_33370_;
                                    phi_20049_ = _e557;
                                    phi_20048_ = (_e524 + 1i);
                                }
                            }
                            let _e561 = local_4;
                            phi_20085_ = mix(_e514, _e561, _e362.w);
                        }
                        let _e564 = phi_20085_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e567 = local_5;
                                if _e567 {
                                    phi_20057_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e570 = global.member_10[0u];
                                let _e573 = min(i32((_e570 + 0.5f)), 7i);
                                if (_e573 <= 0i) {
                                    phi_20057_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e575 = textureDimensions(global_2, 0i);
                                let _e578 = f32(vec2<i32>(_e575).x);
                                phi_20050_ = 0i;
                                loop {
                                    let _e580 = phi_20050_;
                                    phi_20058_ = vec4<f32>();
                                    phi_20053_ = false;
                                    if (_e580 < 7i) {
                                        if (_e580 >= _e573) {
                                            phi_20058_ = vec4<f32>();
                                            phi_20053_ = false;
                                            break;
                                        }
                                        let _e585 = global.member_9[_e580];
                                        let _e591 = ((_e172 - _e585.xy) / vec2((_e585.z * _e578)));
                                        let _e593 = all((_e591 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_2448_ = _e593;
                                        if _e593 {
                                            phi_2448_ = all((_e591 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e597 = phi_2448_;
                                        if _e597 {
                                            let _e601 = vec3<f32>(_e591.x, _e591.y, f32(_e580));
                                            let _e607 = textureSampleLevel(global_4, global_3, vec2<f32>(_e601.x, _e601.y), i32(_e601.z), 0f);
                                            phi_20058_ = clamp(_e607, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_20053_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_20050_ = (_e580 + 1i);
                                    }
                                }
                                let _e611 = phi_20058_;
                                let _e613 = phi_20053_;
                                phi_20057_ = _e611;
                                if _e613 {
                                    break;
                                }
                                let _e614 = (_e573 - 1i);
                                let _e617 = global.member_9[_e614];
                                let _e624 = clamp(((_e172 - _e617.xy) / vec2((_e617.z * _e578))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e628 = vec3<f32>(_e624.x, _e624.y, f32(_e614));
                                let _e634 = textureSampleLevel(global_4, global_3, vec2<f32>(_e628.x, _e628.y), i32(_e628.z), 0f);
                                phi_20057_ = clamp(_e634, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e637 = phi_20057_;
                        let _e639 = ((_e289 & 16u) != 0u);
                        phi_1409_ = _e639;
                        if _e639 {
                            phi_1409_ = (_e637.x > 0.0001f);
                        }
                        let _e643 = phi_1409_;
                        phi_20094_ = _e564;
                        if _e643 {
                            phi_20092_ = 0f;
                            phi_20091_ = 0i;
                            loop {
                                let _e645 = phi_20092_;
                                let _e647 = phi_20091_;
                                local_6 = _e645;
                                if (_e647 < _e245) {
                                    let _e651 = f32((1i << bitcast<u32>(_e647)));
                                    let _e656 = (1f - smoothstep((_e651 * 15f), (_e651 * 30f), _e167));
                                    if (_e656 <= 0f) {
                                        phi_33404_ = _e645;
                                        continue;
                                    }
                                    let _e658 = vec2((0.5f * _e651));
                                    let _e661 = global.member_13;
                                    let _e665 = ((_e172 / _e658) + fract((_e661.xy / _e658)));
                                    let _e669 = vec3<f32>(_e665.x, _e665.y, f32(_e647));
                                    let _e675 = textureSampleLevel(global_14, global_13, vec2<f32>(_e669.x, _e669.y), i32(_e669.z), 0f);
                                    phi_33404_ = (_e645 + (_e675.y * _e656));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e680 = phi_33404_;
                                    phi_20092_ = _e680;
                                    phi_20091_ = (_e647 + 1i);
                                }
                            }
                            let _e684 = local_6;
                            phi_20094_ = mix(_e564, _e684, _e637.x);
                        }
                        let _e687 = phi_20094_;
                        let _e689 = ((_e289 & 32u) != 0u);
                        phi_1427_ = _e689;
                        if _e689 {
                            phi_1427_ = (_e637.y > 0.0001f);
                        }
                        let _e693 = phi_1427_;
                        phi_20098_ = _e687;
                        if _e693 {
                            phi_20096_ = 0f;
                            phi_20095_ = 0i;
                            loop {
                                let _e695 = phi_20096_;
                                let _e697 = phi_20095_;
                                local_7 = _e695;
                                if (_e697 < _e245) {
                                    let _e701 = f32((1i << bitcast<u32>(_e697)));
                                    let _e706 = (1f - smoothstep((_e701 * 15f), (_e701 * 30f), _e167));
                                    if (_e706 <= 0f) {
                                        phi_33405_ = _e695;
                                        continue;
                                    }
                                    let _e708 = vec2((0.5f * _e701));
                                    let _e711 = global.member_13;
                                    let _e715 = ((_e172 / _e708) + fract((_e711.xy / _e708)));
                                    let _e719 = vec3<f32>(_e715.x, _e715.y, f32(_e697));
                                    let _e725 = textureSampleLevel(global_16, global_15, vec2<f32>(_e719.x, _e719.y), i32(_e719.z), 0f);
                                    phi_33405_ = (_e695 + (_e725.y * _e706));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e730 = phi_33405_;
                                    phi_20096_ = _e730;
                                    phi_20095_ = (_e697 + 1i);
                                }
                            }
                            let _e734 = local_7;
                            phi_20098_ = mix(_e687, _e734, _e637.y);
                        }
                        let _e737 = phi_20098_;
                        let _e739 = ((_e289 & 64u) != 0u);
                        phi_1445_ = _e739;
                        if _e739 {
                            phi_1445_ = (_e637.z > 0.0001f);
                        }
                        let _e743 = phi_1445_;
                        phi_20102_ = _e737;
                        if _e743 {
                            phi_20100_ = 0f;
                            phi_20099_ = 0i;
                            loop {
                                let _e745 = phi_20100_;
                                let _e747 = phi_20099_;
                                local_8 = _e745;
                                if (_e747 < _e245) {
                                    let _e751 = f32((1i << bitcast<u32>(_e747)));
                                    let _e756 = (1f - smoothstep((_e751 * 15f), (_e751 * 30f), _e167));
                                    if (_e756 <= 0f) {
                                        phi_33406_ = _e745;
                                        continue;
                                    }
                                    let _e758 = vec2((0.5f * _e751));
                                    let _e761 = global.member_13;
                                    let _e765 = ((_e172 / _e758) + fract((_e761.xy / _e758)));
                                    let _e769 = vec3<f32>(_e765.x, _e765.y, f32(_e747));
                                    let _e775 = textureSampleLevel(global_18, global_17, vec2<f32>(_e769.x, _e769.y), i32(_e769.z), 0f);
                                    phi_33406_ = (_e745 + (_e775.y * _e756));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e780 = phi_33406_;
                                    phi_20100_ = _e780;
                                    phi_20099_ = (_e747 + 1i);
                                }
                            }
                            let _e784 = local_8;
                            phi_20102_ = mix(_e737, _e784, _e637.z);
                        }
                        let _e787 = phi_20102_;
                        let _e789 = ((_e289 & 128u) != 0u);
                        phi_1463_ = _e789;
                        if _e789 {
                            phi_1463_ = (_e637.w > 0.0001f);
                        }
                        let _e793 = phi_1463_;
                        phi_20106_ = _e787;
                        if _e793 {
                            phi_20104_ = 0f;
                            phi_20103_ = 0i;
                            loop {
                                let _e795 = phi_20104_;
                                let _e797 = phi_20103_;
                                local_9 = _e795;
                                if (_e797 < _e245) {
                                    let _e801 = f32((1i << bitcast<u32>(_e797)));
                                    let _e806 = (1f - smoothstep((_e801 * 15f), (_e801 * 30f), _e167));
                                    if (_e806 <= 0f) {
                                        phi_33407_ = _e795;
                                        continue;
                                    }
                                    let _e808 = vec2((0.5f * _e801));
                                    let _e811 = global.member_13;
                                    let _e815 = ((_e172 / _e808) + fract((_e811.xy / _e808)));
                                    let _e819 = vec3<f32>(_e815.x, _e815.y, f32(_e797));
                                    let _e825 = textureSampleLevel(global_20, global_19, vec2<f32>(_e819.x, _e819.y), i32(_e819.z), 0f);
                                    phi_33407_ = (_e795 + (_e825.y * _e806));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e830 = phi_33407_;
                                    phi_20104_ = _e830;
                                    phi_20103_ = (_e797 + 1i);
                                }
                            }
                            let _e834 = local_9;
                            phi_20106_ = mix(_e787, _e834, _e637.w);
                        }
                        let _e837 = phi_20106_;
                        phi_20105_ = _e837;
                    }
                    let _e839 = phi_20105_;
                    let _e842 = global.member_7[2u];
                    let _e846 = global.member_7[3u];
                    phi_20286_ = (_e128 + clamp((_e839 * _e842), -(_e846), _e846));
                    break;
                }
            }
            let _e851 = phi_20286_;
            let _e854 = (_e172 - vec2<f32>(0.35f, 0f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e857 = local_10;
                    let _e7134 = local_112;
                    phi_3203_ = _e7134;
                    if _e857 {
                        let _e860 = global.member_7[1u];
                        phi_3203_ = (_e860 < 0.5f);
                    }
                    let _e863 = phi_3203_;
                    if _e863 {
                        let _e866 = global.member_11[0u];
                        phi_20772_ = _e128;
                        phi_20771_ = 0i;
                        loop {
                            let _e870 = phi_20772_;
                            let _e872 = phi_20771_;
                            local_115 = _e870;
                            if (_e872 < i32(min(_e866, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e874 = (_e872 * 2i);
                                let _e877 = global.member_12[_e874];
                                let _e881 = global.member_12[(_e874 + 1i)];
                                let _e882 = _e877.xy;
                                let _e888 = max(_e877.w, 0.001f);
                                let _e889 = (6.2831855f / _e888);
                                let _e898 = global.member_2[0u];
                                let _e913 = global.member_14[(_e872 / 4i)][(_e872 - (i32(floor((f32(_e872) / f32(4i)))) * 4i))];
                                phi_20772_ = (_e870 + (_e877.z * sin((((_e889 * dot((_e882 / vec2(max(length(_e882), 0.0001f))), _e854)) + (_e898 * (_e889 * (sqrt((1.56131f * _e888)) * _e881.y)))) + _e913))));
                                phi_20771_ = (_e872 + 1i);
                            }
                        }
                        let _e7207 = local_115;
                        phi_20773_ = _e7207;
                        break;
                    }
                    let _e922 = global.member_7[1u];
                    let _e924 = i32(min(_e922, 16f));
                    phi_20288_ = 0f;
                    phi_20287_ = 0i;
                    loop {
                        let _e926 = phi_20288_;
                        let _e928 = phi_20287_;
                        local_11 = _e926;
                        local_113 = _e926;
                        local_114 = _e926;
                        if (_e928 < _e924) {
                            let _e932 = f32((1i << bitcast<u32>(_e928)));
                            let _e937 = (1f - smoothstep((_e932 * 15f), (_e932 * 30f), _e167));
                            if (_e937 <= 0f) {
                                phi_33408_ = _e926;
                                continue;
                            }
                            let _e939 = vec2((0.5f * _e932));
                            let _e942 = global.member_13;
                            let _e946 = ((_e854 / _e939) + fract((_e942.xy / _e939)));
                            let _e950 = vec3<f32>(_e946.x, _e946.y, f32(_e928));
                            let _e956 = textureSampleLevel(global_22, global_21, vec2<f32>(_e950.x, _e950.y), i32(_e950.z), 0f);
                            phi_33408_ = (_e926 + (_e956.y * _e937));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e961 = phi_33408_;
                            phi_20288_ = _e961;
                            phi_20287_ = (_e928 + 1i);
                        }
                    }
                    let _e965 = global.member_8[0u];
                    let _e968 = u32((max(_e965, 0f) + 0.5f));
                    let _e7204 = local_114;
                    phi_20592_ = _e7204;
                    if (_e968 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e971 = (_e968 == 0u);
                                local_16 = _e971;
                                if _e971 {
                                    phi_20296_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e974 = global.member_10[0u];
                                let _e977 = min(i32((_e974 + 0.5f)), 7i);
                                if (_e977 <= 0i) {
                                    phi_20296_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e979 = textureDimensions(global_2, 0i);
                                let _e982 = f32(vec2<i32>(_e979).x);
                                phi_20289_ = 0i;
                                loop {
                                    let _e984 = phi_20289_;
                                    phi_20297_ = vec4<f32>();
                                    phi_20292_ = false;
                                    if (_e984 < 7i) {
                                        if (_e984 >= _e977) {
                                            phi_20297_ = vec4<f32>();
                                            phi_20292_ = false;
                                            break;
                                        }
                                        let _e989 = global.member_9[_e984];
                                        let _e995 = ((_e854 - _e989.xy) / vec2((_e989.z * _e982)));
                                        let _e997 = all((_e995 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_3611_ = _e997;
                                        if _e997 {
                                            phi_3611_ = all((_e995 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e1001 = phi_3611_;
                                        if _e1001 {
                                            let _e1005 = vec3<f32>(_e995.x, _e995.y, f32(_e984));
                                            let _e1011 = textureSampleLevel(global_2, global_1, vec2<f32>(_e1005.x, _e1005.y), i32(_e1005.z), 0f);
                                            phi_20297_ = clamp(_e1011, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_20292_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_20289_ = (_e984 + 1i);
                                    }
                                }
                                let _e1015 = phi_20297_;
                                let _e1017 = phi_20292_;
                                phi_20296_ = _e1015;
                                if _e1017 {
                                    break;
                                }
                                let _e1018 = (_e977 - 1i);
                                let _e1021 = global.member_9[_e1018];
                                let _e1028 = clamp(((_e854 - _e1021.xy) / vec2((_e1021.z * _e982))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e1032 = vec3<f32>(_e1028.x, _e1028.y, f32(_e1018));
                                let _e1038 = textureSampleLevel(global_2, global_1, vec2<f32>(_e1032.x, _e1032.y), i32(_e1032.z), 0f);
                                phi_20296_ = clamp(_e1038, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e1041 = phi_20296_;
                        let _e1043 = ((_e968 & 1u) != 0u);
                        phi_3225_ = _e1043;
                        if _e1043 {
                            phi_3225_ = (_e1041.x > 0.0001f);
                        }
                        let _e1047 = phi_3225_;
                        let _e7153 = local_113;
                        phi_20420_ = _e7153;
                        if _e1047 {
                            phi_20418_ = 0f;
                            phi_20417_ = 0i;
                            loop {
                                let _e1049 = phi_20418_;
                                let _e1051 = phi_20417_;
                                local_12 = _e1049;
                                if (_e1051 < _e924) {
                                    let _e1055 = f32((1i << bitcast<u32>(_e1051)));
                                    let _e1060 = (1f - smoothstep((_e1055 * 15f), (_e1055 * 30f), _e167));
                                    if (_e1060 <= 0f) {
                                        phi_33410_ = _e1049;
                                        continue;
                                    }
                                    let _e1062 = vec2((0.5f * _e1055));
                                    let _e1065 = global.member_13;
                                    let _e1069 = ((_e854 / _e1062) + fract((_e1065.xy / _e1062)));
                                    let _e1073 = vec3<f32>(_e1069.x, _e1069.y, f32(_e1051));
                                    let _e1079 = textureSampleLevel(global_6, global_5, vec2<f32>(_e1073.x, _e1073.y), i32(_e1073.z), 0f);
                                    phi_33410_ = (_e1049 + (_e1079.y * _e1060));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1084 = phi_33410_;
                                    phi_20418_ = _e1084;
                                    phi_20417_ = (_e1051 + 1i);
                                }
                            }
                            let _e1088 = local_11;
                            let _e1090 = local_12;
                            phi_20420_ = mix(_e1088, _e1090, _e1041.x);
                        }
                        let _e1093 = phi_20420_;
                        let _e1095 = ((_e968 & 2u) != 0u);
                        phi_3243_ = _e1095;
                        if _e1095 {
                            phi_3243_ = (_e1041.y > 0.0001f);
                        }
                        let _e1099 = phi_3243_;
                        phi_20424_ = _e1093;
                        if _e1099 {
                            phi_20422_ = 0f;
                            phi_20421_ = 0i;
                            loop {
                                let _e1101 = phi_20422_;
                                let _e1103 = phi_20421_;
                                local_13 = _e1101;
                                if (_e1103 < _e924) {
                                    let _e1107 = f32((1i << bitcast<u32>(_e1103)));
                                    let _e1112 = (1f - smoothstep((_e1107 * 15f), (_e1107 * 30f), _e167));
                                    if (_e1112 <= 0f) {
                                        phi_33411_ = _e1101;
                                        continue;
                                    }
                                    let _e1114 = vec2((0.5f * _e1107));
                                    let _e1117 = global.member_13;
                                    let _e1121 = ((_e854 / _e1114) + fract((_e1117.xy / _e1114)));
                                    let _e1125 = vec3<f32>(_e1121.x, _e1121.y, f32(_e1103));
                                    let _e1131 = textureSampleLevel(global_8, global_7, vec2<f32>(_e1125.x, _e1125.y), i32(_e1125.z), 0f);
                                    phi_33411_ = (_e1101 + (_e1131.y * _e1112));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1136 = phi_33411_;
                                    phi_20422_ = _e1136;
                                    phi_20421_ = (_e1103 + 1i);
                                }
                            }
                            let _e1140 = local_13;
                            phi_20424_ = mix(_e1093, _e1140, _e1041.y);
                        }
                        let _e1143 = phi_20424_;
                        let _e1145 = ((_e968 & 4u) != 0u);
                        phi_3261_ = _e1145;
                        if _e1145 {
                            phi_3261_ = (_e1041.z > 0.0001f);
                        }
                        let _e1149 = phi_3261_;
                        phi_20428_ = _e1143;
                        if _e1149 {
                            phi_20426_ = 0f;
                            phi_20425_ = 0i;
                            loop {
                                let _e1151 = phi_20426_;
                                let _e1153 = phi_20425_;
                                local_14 = _e1151;
                                if (_e1153 < _e924) {
                                    let _e1157 = f32((1i << bitcast<u32>(_e1153)));
                                    let _e1162 = (1f - smoothstep((_e1157 * 15f), (_e1157 * 30f), _e167));
                                    if (_e1162 <= 0f) {
                                        phi_33412_ = _e1151;
                                        continue;
                                    }
                                    let _e1164 = vec2((0.5f * _e1157));
                                    let _e1167 = global.member_13;
                                    let _e1171 = ((_e854 / _e1164) + fract((_e1167.xy / _e1164)));
                                    let _e1175 = vec3<f32>(_e1171.x, _e1171.y, f32(_e1153));
                                    let _e1181 = textureSampleLevel(global_10, global_9, vec2<f32>(_e1175.x, _e1175.y), i32(_e1175.z), 0f);
                                    phi_33412_ = (_e1151 + (_e1181.y * _e1162));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1186 = phi_33412_;
                                    phi_20426_ = _e1186;
                                    phi_20425_ = (_e1153 + 1i);
                                }
                            }
                            let _e1190 = local_14;
                            phi_20428_ = mix(_e1143, _e1190, _e1041.z);
                        }
                        let _e1193 = phi_20428_;
                        let _e1195 = ((_e968 & 8u) != 0u);
                        phi_3279_ = _e1195;
                        if _e1195 {
                            phi_3279_ = (_e1041.w > 0.0001f);
                        }
                        let _e1199 = phi_3279_;
                        phi_20572_ = _e1193;
                        if _e1199 {
                            phi_20430_ = 0f;
                            phi_20429_ = 0i;
                            loop {
                                let _e1201 = phi_20430_;
                                let _e1203 = phi_20429_;
                                local_15 = _e1201;
                                if (_e1203 < _e924) {
                                    let _e1207 = f32((1i << bitcast<u32>(_e1203)));
                                    let _e1212 = (1f - smoothstep((_e1207 * 15f), (_e1207 * 30f), _e167));
                                    if (_e1212 <= 0f) {
                                        phi_33413_ = _e1201;
                                        continue;
                                    }
                                    let _e1214 = vec2((0.5f * _e1207));
                                    let _e1217 = global.member_13;
                                    let _e1221 = ((_e854 / _e1214) + fract((_e1217.xy / _e1214)));
                                    let _e1225 = vec3<f32>(_e1221.x, _e1221.y, f32(_e1203));
                                    let _e1231 = textureSampleLevel(global_12, global_11, vec2<f32>(_e1225.x, _e1225.y), i32(_e1225.z), 0f);
                                    phi_33413_ = (_e1201 + (_e1231.y * _e1212));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1236 = phi_33413_;
                                    phi_20430_ = _e1236;
                                    phi_20429_ = (_e1203 + 1i);
                                }
                            }
                            let _e1240 = local_15;
                            phi_20572_ = mix(_e1193, _e1240, _e1041.w);
                        }
                        let _e1243 = phi_20572_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e1246 = local_16;
                                if _e1246 {
                                    phi_20438_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1249 = global.member_10[0u];
                                let _e1252 = min(i32((_e1249 + 0.5f)), 7i);
                                if (_e1252 <= 0i) {
                                    phi_20438_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1254 = textureDimensions(global_2, 0i);
                                let _e1257 = f32(vec2<i32>(_e1254).x);
                                phi_20431_ = 0i;
                                loop {
                                    let _e1259 = phi_20431_;
                                    phi_20439_ = vec4<f32>();
                                    phi_20434_ = false;
                                    if (_e1259 < 7i) {
                                        if (_e1259 >= _e1252) {
                                            phi_20439_ = vec4<f32>();
                                            phi_20434_ = false;
                                            break;
                                        }
                                        let _e1264 = global.member_9[_e1259];
                                        let _e1270 = ((_e854 - _e1264.xy) / vec2((_e1264.z * _e1257)));
                                        let _e1272 = all((_e1270 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_4338_ = _e1272;
                                        if _e1272 {
                                            phi_4338_ = all((_e1270 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e1276 = phi_4338_;
                                        if _e1276 {
                                            let _e1280 = vec3<f32>(_e1270.x, _e1270.y, f32(_e1259));
                                            let _e1286 = textureSampleLevel(global_4, global_3, vec2<f32>(_e1280.x, _e1280.y), i32(_e1280.z), 0f);
                                            phi_20439_ = clamp(_e1286, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_20434_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_20431_ = (_e1259 + 1i);
                                    }
                                }
                                let _e1290 = phi_20439_;
                                let _e1292 = phi_20434_;
                                phi_20438_ = _e1290;
                                if _e1292 {
                                    break;
                                }
                                let _e1293 = (_e1252 - 1i);
                                let _e1296 = global.member_9[_e1293];
                                let _e1303 = clamp(((_e854 - _e1296.xy) / vec2((_e1296.z * _e1257))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e1307 = vec3<f32>(_e1303.x, _e1303.y, f32(_e1293));
                                let _e1313 = textureSampleLevel(global_4, global_3, vec2<f32>(_e1307.x, _e1307.y), i32(_e1307.z), 0f);
                                phi_20438_ = clamp(_e1313, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e1316 = phi_20438_;
                        let _e1318 = ((_e968 & 16u) != 0u);
                        phi_3299_ = _e1318;
                        if _e1318 {
                            phi_3299_ = (_e1316.x > 0.0001f);
                        }
                        let _e1322 = phi_3299_;
                        phi_20581_ = _e1243;
                        if _e1322 {
                            phi_20579_ = 0f;
                            phi_20578_ = 0i;
                            loop {
                                let _e1324 = phi_20579_;
                                let _e1326 = phi_20578_;
                                local_17 = _e1324;
                                if (_e1326 < _e924) {
                                    let _e1330 = f32((1i << bitcast<u32>(_e1326)));
                                    let _e1335 = (1f - smoothstep((_e1330 * 15f), (_e1330 * 30f), _e167));
                                    if (_e1335 <= 0f) {
                                        phi_33447_ = _e1324;
                                        continue;
                                    }
                                    let _e1337 = vec2((0.5f * _e1330));
                                    let _e1340 = global.member_13;
                                    let _e1344 = ((_e854 / _e1337) + fract((_e1340.xy / _e1337)));
                                    let _e1348 = vec3<f32>(_e1344.x, _e1344.y, f32(_e1326));
                                    let _e1354 = textureSampleLevel(global_14, global_13, vec2<f32>(_e1348.x, _e1348.y), i32(_e1348.z), 0f);
                                    phi_33447_ = (_e1324 + (_e1354.y * _e1335));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1359 = phi_33447_;
                                    phi_20579_ = _e1359;
                                    phi_20578_ = (_e1326 + 1i);
                                }
                            }
                            let _e1363 = local_17;
                            phi_20581_ = mix(_e1243, _e1363, _e1316.x);
                        }
                        let _e1366 = phi_20581_;
                        let _e1368 = ((_e968 & 32u) != 0u);
                        phi_3317_ = _e1368;
                        if _e1368 {
                            phi_3317_ = (_e1316.y > 0.0001f);
                        }
                        let _e1372 = phi_3317_;
                        phi_20585_ = _e1366;
                        if _e1372 {
                            phi_20583_ = 0f;
                            phi_20582_ = 0i;
                            loop {
                                let _e1374 = phi_20583_;
                                let _e1376 = phi_20582_;
                                local_18 = _e1374;
                                if (_e1376 < _e924) {
                                    let _e1380 = f32((1i << bitcast<u32>(_e1376)));
                                    let _e1385 = (1f - smoothstep((_e1380 * 15f), (_e1380 * 30f), _e167));
                                    if (_e1385 <= 0f) {
                                        phi_33448_ = _e1374;
                                        continue;
                                    }
                                    let _e1387 = vec2((0.5f * _e1380));
                                    let _e1390 = global.member_13;
                                    let _e1394 = ((_e854 / _e1387) + fract((_e1390.xy / _e1387)));
                                    let _e1398 = vec3<f32>(_e1394.x, _e1394.y, f32(_e1376));
                                    let _e1404 = textureSampleLevel(global_16, global_15, vec2<f32>(_e1398.x, _e1398.y), i32(_e1398.z), 0f);
                                    phi_33448_ = (_e1374 + (_e1404.y * _e1385));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1409 = phi_33448_;
                                    phi_20583_ = _e1409;
                                    phi_20582_ = (_e1376 + 1i);
                                }
                            }
                            let _e1413 = local_18;
                            phi_20585_ = mix(_e1366, _e1413, _e1316.y);
                        }
                        let _e1416 = phi_20585_;
                        let _e1418 = ((_e968 & 64u) != 0u);
                        phi_3335_ = _e1418;
                        if _e1418 {
                            phi_3335_ = (_e1316.z > 0.0001f);
                        }
                        let _e1422 = phi_3335_;
                        phi_20589_ = _e1416;
                        if _e1422 {
                            phi_20587_ = 0f;
                            phi_20586_ = 0i;
                            loop {
                                let _e1424 = phi_20587_;
                                let _e1426 = phi_20586_;
                                local_19 = _e1424;
                                if (_e1426 < _e924) {
                                    let _e1430 = f32((1i << bitcast<u32>(_e1426)));
                                    let _e1435 = (1f - smoothstep((_e1430 * 15f), (_e1430 * 30f), _e167));
                                    if (_e1435 <= 0f) {
                                        phi_33449_ = _e1424;
                                        continue;
                                    }
                                    let _e1437 = vec2((0.5f * _e1430));
                                    let _e1440 = global.member_13;
                                    let _e1444 = ((_e854 / _e1437) + fract((_e1440.xy / _e1437)));
                                    let _e1448 = vec3<f32>(_e1444.x, _e1444.y, f32(_e1426));
                                    let _e1454 = textureSampleLevel(global_18, global_17, vec2<f32>(_e1448.x, _e1448.y), i32(_e1448.z), 0f);
                                    phi_33449_ = (_e1424 + (_e1454.y * _e1435));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1459 = phi_33449_;
                                    phi_20587_ = _e1459;
                                    phi_20586_ = (_e1426 + 1i);
                                }
                            }
                            let _e1463 = local_19;
                            phi_20589_ = mix(_e1416, _e1463, _e1316.z);
                        }
                        let _e1466 = phi_20589_;
                        let _e1468 = ((_e968 & 128u) != 0u);
                        phi_3353_ = _e1468;
                        if _e1468 {
                            phi_3353_ = (_e1316.w > 0.0001f);
                        }
                        let _e1472 = phi_3353_;
                        phi_20593_ = _e1466;
                        if _e1472 {
                            phi_20591_ = 0f;
                            phi_20590_ = 0i;
                            loop {
                                let _e1474 = phi_20591_;
                                let _e1476 = phi_20590_;
                                local_20 = _e1474;
                                if (_e1476 < _e924) {
                                    let _e1480 = f32((1i << bitcast<u32>(_e1476)));
                                    let _e1485 = (1f - smoothstep((_e1480 * 15f), (_e1480 * 30f), _e167));
                                    if (_e1485 <= 0f) {
                                        phi_33450_ = _e1474;
                                        continue;
                                    }
                                    let _e1487 = vec2((0.5f * _e1480));
                                    let _e1490 = global.member_13;
                                    let _e1494 = ((_e854 / _e1487) + fract((_e1490.xy / _e1487)));
                                    let _e1498 = vec3<f32>(_e1494.x, _e1494.y, f32(_e1476));
                                    let _e1504 = textureSampleLevel(global_20, global_19, vec2<f32>(_e1498.x, _e1498.y), i32(_e1498.z), 0f);
                                    phi_33450_ = (_e1474 + (_e1504.y * _e1485));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1509 = phi_33450_;
                                    phi_20591_ = _e1509;
                                    phi_20590_ = (_e1476 + 1i);
                                }
                            }
                            let _e1513 = local_20;
                            phi_20593_ = mix(_e1466, _e1513, _e1316.w);
                        }
                        let _e1516 = phi_20593_;
                        phi_20592_ = _e1516;
                    }
                    let _e1518 = phi_20592_;
                    let _e1521 = global.member_7[2u];
                    let _e1525 = global.member_7[3u];
                    phi_20773_ = (_e128 + clamp((_e1518 * _e1521), -(_e1525), _e1525));
                    break;
                }
            }
            let _e1530 = phi_20773_;
            let _e1531 = (_e172 + vec2<f32>(0.35f, 0f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e1534 = local_21;
                    let _e7211 = local_116;
                    phi_5044_ = _e7211;
                    if _e1534 {
                        let _e1537 = global.member_7[1u];
                        phi_5044_ = (_e1537 < 0.5f);
                    }
                    let _e1540 = phi_5044_;
                    if _e1540 {
                        let _e1543 = global.member_11[0u];
                        phi_21471_ = _e128;
                        phi_21470_ = 0i;
                        loop {
                            let _e1547 = phi_21471_;
                            let _e1549 = phi_21470_;
                            local_119 = _e1547;
                            if (_e1549 < i32(min(_e1543, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e1551 = (_e1549 * 2i);
                                let _e1554 = global.member_12[_e1551];
                                let _e1558 = global.member_12[(_e1551 + 1i)];
                                let _e1559 = _e1554.xy;
                                let _e1565 = max(_e1554.w, 0.001f);
                                let _e1566 = (6.2831855f / _e1565);
                                let _e1575 = global.member_2[0u];
                                let _e1590 = global.member_14[(_e1549 / 4i)][(_e1549 - (i32(floor((f32(_e1549) / f32(4i)))) * 4i))];
                                phi_21471_ = (_e1547 + (_e1554.z * sin((((_e1566 * dot((_e1559 / vec2(max(length(_e1559), 0.0001f))), _e1531)) + (_e1575 * (_e1566 * (sqrt((1.56131f * _e1565)) * _e1558.y)))) + _e1590))));
                                phi_21470_ = (_e1549 + 1i);
                            }
                        }
                        let _e7284 = local_119;
                        phi_21472_ = _e7284;
                        break;
                    }
                    let _e1599 = global.member_7[1u];
                    let _e1601 = i32(min(_e1599, 16f));
                    phi_20775_ = 0f;
                    phi_20774_ = 0i;
                    loop {
                        let _e1603 = phi_20775_;
                        let _e1605 = phi_20774_;
                        local_22 = _e1603;
                        local_117 = _e1603;
                        local_118 = _e1603;
                        if (_e1605 < _e1601) {
                            let _e1609 = f32((1i << bitcast<u32>(_e1605)));
                            let _e1614 = (1f - smoothstep((_e1609 * 15f), (_e1609 * 30f), _e167));
                            if (_e1614 <= 0f) {
                                phi_33451_ = _e1603;
                                continue;
                            }
                            let _e1616 = vec2((0.5f * _e1609));
                            let _e1619 = global.member_13;
                            let _e1623 = ((_e1531 / _e1616) + fract((_e1619.xy / _e1616)));
                            let _e1627 = vec3<f32>(_e1623.x, _e1623.y, f32(_e1605));
                            let _e1633 = textureSampleLevel(global_22, global_21, vec2<f32>(_e1627.x, _e1627.y), i32(_e1627.z), 0f);
                            phi_33451_ = (_e1603 + (_e1633.y * _e1614));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e1638 = phi_33451_;
                            phi_20775_ = _e1638;
                            phi_20774_ = (_e1605 + 1i);
                        }
                    }
                    let _e1642 = global.member_8[0u];
                    let _e1645 = u32((max(_e1642, 0f) + 0.5f));
                    let _e7281 = local_118;
                    phi_21291_ = _e7281;
                    if (_e1645 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e1648 = (_e1645 == 0u);
                                local_27 = _e1648;
                                if _e1648 {
                                    phi_20783_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1651 = global.member_10[0u];
                                let _e1654 = min(i32((_e1651 + 0.5f)), 7i);
                                if (_e1654 <= 0i) {
                                    phi_20783_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1656 = textureDimensions(global_2, 0i);
                                let _e1659 = f32(vec2<i32>(_e1656).x);
                                phi_20776_ = 0i;
                                loop {
                                    let _e1661 = phi_20776_;
                                    phi_20784_ = vec4<f32>();
                                    phi_20779_ = false;
                                    if (_e1661 < 7i) {
                                        if (_e1661 >= _e1654) {
                                            phi_20784_ = vec4<f32>();
                                            phi_20779_ = false;
                                            break;
                                        }
                                        let _e1666 = global.member_9[_e1661];
                                        let _e1672 = ((_e1531 - _e1666.xy) / vec2((_e1666.z * _e1659)));
                                        let _e1674 = all((_e1672 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_5452_ = _e1674;
                                        if _e1674 {
                                            phi_5452_ = all((_e1672 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e1678 = phi_5452_;
                                        if _e1678 {
                                            let _e1682 = vec3<f32>(_e1672.x, _e1672.y, f32(_e1661));
                                            let _e1688 = textureSampleLevel(global_2, global_1, vec2<f32>(_e1682.x, _e1682.y), i32(_e1682.z), 0f);
                                            phi_20784_ = clamp(_e1688, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_20779_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_20776_ = (_e1661 + 1i);
                                    }
                                }
                                let _e1692 = phi_20784_;
                                let _e1694 = phi_20779_;
                                phi_20783_ = _e1692;
                                if _e1694 {
                                    break;
                                }
                                let _e1695 = (_e1654 - 1i);
                                let _e1698 = global.member_9[_e1695];
                                let _e1705 = clamp(((_e1531 - _e1698.xy) / vec2((_e1698.z * _e1659))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e1709 = vec3<f32>(_e1705.x, _e1705.y, f32(_e1695));
                                let _e1715 = textureSampleLevel(global_2, global_1, vec2<f32>(_e1709.x, _e1709.y), i32(_e1709.z), 0f);
                                phi_20783_ = clamp(_e1715, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e1718 = phi_20783_;
                        let _e1720 = ((_e1645 & 1u) != 0u);
                        phi_5066_ = _e1720;
                        if _e1720 {
                            phi_5066_ = (_e1718.x > 0.0001f);
                        }
                        let _e1724 = phi_5066_;
                        let _e7230 = local_117;
                        phi_21013_ = _e7230;
                        if _e1724 {
                            phi_21011_ = 0f;
                            phi_21010_ = 0i;
                            loop {
                                let _e1726 = phi_21011_;
                                let _e1728 = phi_21010_;
                                local_23 = _e1726;
                                if (_e1728 < _e1601) {
                                    let _e1732 = f32((1i << bitcast<u32>(_e1728)));
                                    let _e1737 = (1f - smoothstep((_e1732 * 15f), (_e1732 * 30f), _e167));
                                    if (_e1737 <= 0f) {
                                        phi_33453_ = _e1726;
                                        continue;
                                    }
                                    let _e1739 = vec2((0.5f * _e1732));
                                    let _e1742 = global.member_13;
                                    let _e1746 = ((_e1531 / _e1739) + fract((_e1742.xy / _e1739)));
                                    let _e1750 = vec3<f32>(_e1746.x, _e1746.y, f32(_e1728));
                                    let _e1756 = textureSampleLevel(global_6, global_5, vec2<f32>(_e1750.x, _e1750.y), i32(_e1750.z), 0f);
                                    phi_33453_ = (_e1726 + (_e1756.y * _e1737));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1761 = phi_33453_;
                                    phi_21011_ = _e1761;
                                    phi_21010_ = (_e1728 + 1i);
                                }
                            }
                            let _e1765 = local_22;
                            let _e1767 = local_23;
                            phi_21013_ = mix(_e1765, _e1767, _e1718.x);
                        }
                        let _e1770 = phi_21013_;
                        let _e1772 = ((_e1645 & 2u) != 0u);
                        phi_5084_ = _e1772;
                        if _e1772 {
                            phi_5084_ = (_e1718.y > 0.0001f);
                        }
                        let _e1776 = phi_5084_;
                        phi_21017_ = _e1770;
                        if _e1776 {
                            phi_21015_ = 0f;
                            phi_21014_ = 0i;
                            loop {
                                let _e1778 = phi_21015_;
                                let _e1780 = phi_21014_;
                                local_24 = _e1778;
                                if (_e1780 < _e1601) {
                                    let _e1784 = f32((1i << bitcast<u32>(_e1780)));
                                    let _e1789 = (1f - smoothstep((_e1784 * 15f), (_e1784 * 30f), _e167));
                                    if (_e1789 <= 0f) {
                                        phi_33454_ = _e1778;
                                        continue;
                                    }
                                    let _e1791 = vec2((0.5f * _e1784));
                                    let _e1794 = global.member_13;
                                    let _e1798 = ((_e1531 / _e1791) + fract((_e1794.xy / _e1791)));
                                    let _e1802 = vec3<f32>(_e1798.x, _e1798.y, f32(_e1780));
                                    let _e1808 = textureSampleLevel(global_8, global_7, vec2<f32>(_e1802.x, _e1802.y), i32(_e1802.z), 0f);
                                    phi_33454_ = (_e1778 + (_e1808.y * _e1789));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1813 = phi_33454_;
                                    phi_21015_ = _e1813;
                                    phi_21014_ = (_e1780 + 1i);
                                }
                            }
                            let _e1817 = local_24;
                            phi_21017_ = mix(_e1770, _e1817, _e1718.y);
                        }
                        let _e1820 = phi_21017_;
                        let _e1822 = ((_e1645 & 4u) != 0u);
                        phi_5102_ = _e1822;
                        if _e1822 {
                            phi_5102_ = (_e1718.z > 0.0001f);
                        }
                        let _e1826 = phi_5102_;
                        phi_21021_ = _e1820;
                        if _e1826 {
                            phi_21019_ = 0f;
                            phi_21018_ = 0i;
                            loop {
                                let _e1828 = phi_21019_;
                                let _e1830 = phi_21018_;
                                local_25 = _e1828;
                                if (_e1830 < _e1601) {
                                    let _e1834 = f32((1i << bitcast<u32>(_e1830)));
                                    let _e1839 = (1f - smoothstep((_e1834 * 15f), (_e1834 * 30f), _e167));
                                    if (_e1839 <= 0f) {
                                        phi_33455_ = _e1828;
                                        continue;
                                    }
                                    let _e1841 = vec2((0.5f * _e1834));
                                    let _e1844 = global.member_13;
                                    let _e1848 = ((_e1531 / _e1841) + fract((_e1844.xy / _e1841)));
                                    let _e1852 = vec3<f32>(_e1848.x, _e1848.y, f32(_e1830));
                                    let _e1858 = textureSampleLevel(global_10, global_9, vec2<f32>(_e1852.x, _e1852.y), i32(_e1852.z), 0f);
                                    phi_33455_ = (_e1828 + (_e1858.y * _e1839));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1863 = phi_33455_;
                                    phi_21019_ = _e1863;
                                    phi_21018_ = (_e1830 + 1i);
                                }
                            }
                            let _e1867 = local_25;
                            phi_21021_ = mix(_e1820, _e1867, _e1718.z);
                        }
                        let _e1870 = phi_21021_;
                        let _e1872 = ((_e1645 & 8u) != 0u);
                        phi_5120_ = _e1872;
                        if _e1872 {
                            phi_5120_ = (_e1718.w > 0.0001f);
                        }
                        let _e1876 = phi_5120_;
                        phi_21271_ = _e1870;
                        if _e1876 {
                            phi_21023_ = 0f;
                            phi_21022_ = 0i;
                            loop {
                                let _e1878 = phi_21023_;
                                let _e1880 = phi_21022_;
                                local_26 = _e1878;
                                if (_e1880 < _e1601) {
                                    let _e1884 = f32((1i << bitcast<u32>(_e1880)));
                                    let _e1889 = (1f - smoothstep((_e1884 * 15f), (_e1884 * 30f), _e167));
                                    if (_e1889 <= 0f) {
                                        phi_33456_ = _e1878;
                                        continue;
                                    }
                                    let _e1891 = vec2((0.5f * _e1884));
                                    let _e1894 = global.member_13;
                                    let _e1898 = ((_e1531 / _e1891) + fract((_e1894.xy / _e1891)));
                                    let _e1902 = vec3<f32>(_e1898.x, _e1898.y, f32(_e1880));
                                    let _e1908 = textureSampleLevel(global_12, global_11, vec2<f32>(_e1902.x, _e1902.y), i32(_e1902.z), 0f);
                                    phi_33456_ = (_e1878 + (_e1908.y * _e1889));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e1913 = phi_33456_;
                                    phi_21023_ = _e1913;
                                    phi_21022_ = (_e1880 + 1i);
                                }
                            }
                            let _e1917 = local_26;
                            phi_21271_ = mix(_e1870, _e1917, _e1718.w);
                        }
                        let _e1920 = phi_21271_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e1923 = local_27;
                                if _e1923 {
                                    phi_21031_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1926 = global.member_10[0u];
                                let _e1929 = min(i32((_e1926 + 0.5f)), 7i);
                                if (_e1929 <= 0i) {
                                    phi_21031_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e1931 = textureDimensions(global_2, 0i);
                                let _e1934 = f32(vec2<i32>(_e1931).x);
                                phi_21024_ = 0i;
                                loop {
                                    let _e1936 = phi_21024_;
                                    phi_21032_ = vec4<f32>();
                                    phi_21027_ = false;
                                    if (_e1936 < 7i) {
                                        if (_e1936 >= _e1929) {
                                            phi_21032_ = vec4<f32>();
                                            phi_21027_ = false;
                                            break;
                                        }
                                        let _e1941 = global.member_9[_e1936];
                                        let _e1947 = ((_e1531 - _e1941.xy) / vec2((_e1941.z * _e1934)));
                                        let _e1949 = all((_e1947 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_6179_ = _e1949;
                                        if _e1949 {
                                            phi_6179_ = all((_e1947 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e1953 = phi_6179_;
                                        if _e1953 {
                                            let _e1957 = vec3<f32>(_e1947.x, _e1947.y, f32(_e1936));
                                            let _e1963 = textureSampleLevel(global_4, global_3, vec2<f32>(_e1957.x, _e1957.y), i32(_e1957.z), 0f);
                                            phi_21032_ = clamp(_e1963, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_21027_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_21024_ = (_e1936 + 1i);
                                    }
                                }
                                let _e1967 = phi_21032_;
                                let _e1969 = phi_21027_;
                                phi_21031_ = _e1967;
                                if _e1969 {
                                    break;
                                }
                                let _e1970 = (_e1929 - 1i);
                                let _e1973 = global.member_9[_e1970];
                                let _e1980 = clamp(((_e1531 - _e1973.xy) / vec2((_e1973.z * _e1934))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e1984 = vec3<f32>(_e1980.x, _e1980.y, f32(_e1970));
                                let _e1990 = textureSampleLevel(global_4, global_3, vec2<f32>(_e1984.x, _e1984.y), i32(_e1984.z), 0f);
                                phi_21031_ = clamp(_e1990, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e1993 = phi_21031_;
                        let _e1995 = ((_e1645 & 16u) != 0u);
                        phi_5140_ = _e1995;
                        if _e1995 {
                            phi_5140_ = (_e1993.x > 0.0001f);
                        }
                        let _e1999 = phi_5140_;
                        phi_21280_ = _e1920;
                        if _e1999 {
                            phi_21278_ = 0f;
                            phi_21277_ = 0i;
                            loop {
                                let _e2001 = phi_21278_;
                                let _e2003 = phi_21277_;
                                local_28 = _e2001;
                                if (_e2003 < _e1601) {
                                    let _e2007 = f32((1i << bitcast<u32>(_e2003)));
                                    let _e2012 = (1f - smoothstep((_e2007 * 15f), (_e2007 * 30f), _e167));
                                    if (_e2012 <= 0f) {
                                        phi_33490_ = _e2001;
                                        continue;
                                    }
                                    let _e2014 = vec2((0.5f * _e2007));
                                    let _e2017 = global.member_13;
                                    let _e2021 = ((_e1531 / _e2014) + fract((_e2017.xy / _e2014)));
                                    let _e2025 = vec3<f32>(_e2021.x, _e2021.y, f32(_e2003));
                                    let _e2031 = textureSampleLevel(global_14, global_13, vec2<f32>(_e2025.x, _e2025.y), i32(_e2025.z), 0f);
                                    phi_33490_ = (_e2001 + (_e2031.y * _e2012));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2036 = phi_33490_;
                                    phi_21278_ = _e2036;
                                    phi_21277_ = (_e2003 + 1i);
                                }
                            }
                            let _e2040 = local_28;
                            phi_21280_ = mix(_e1920, _e2040, _e1993.x);
                        }
                        let _e2043 = phi_21280_;
                        let _e2045 = ((_e1645 & 32u) != 0u);
                        phi_5158_ = _e2045;
                        if _e2045 {
                            phi_5158_ = (_e1993.y > 0.0001f);
                        }
                        let _e2049 = phi_5158_;
                        phi_21284_ = _e2043;
                        if _e2049 {
                            phi_21282_ = 0f;
                            phi_21281_ = 0i;
                            loop {
                                let _e2051 = phi_21282_;
                                let _e2053 = phi_21281_;
                                local_29 = _e2051;
                                if (_e2053 < _e1601) {
                                    let _e2057 = f32((1i << bitcast<u32>(_e2053)));
                                    let _e2062 = (1f - smoothstep((_e2057 * 15f), (_e2057 * 30f), _e167));
                                    if (_e2062 <= 0f) {
                                        phi_33491_ = _e2051;
                                        continue;
                                    }
                                    let _e2064 = vec2((0.5f * _e2057));
                                    let _e2067 = global.member_13;
                                    let _e2071 = ((_e1531 / _e2064) + fract((_e2067.xy / _e2064)));
                                    let _e2075 = vec3<f32>(_e2071.x, _e2071.y, f32(_e2053));
                                    let _e2081 = textureSampleLevel(global_16, global_15, vec2<f32>(_e2075.x, _e2075.y), i32(_e2075.z), 0f);
                                    phi_33491_ = (_e2051 + (_e2081.y * _e2062));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2086 = phi_33491_;
                                    phi_21282_ = _e2086;
                                    phi_21281_ = (_e2053 + 1i);
                                }
                            }
                            let _e2090 = local_29;
                            phi_21284_ = mix(_e2043, _e2090, _e1993.y);
                        }
                        let _e2093 = phi_21284_;
                        let _e2095 = ((_e1645 & 64u) != 0u);
                        phi_5176_ = _e2095;
                        if _e2095 {
                            phi_5176_ = (_e1993.z > 0.0001f);
                        }
                        let _e2099 = phi_5176_;
                        phi_21288_ = _e2093;
                        if _e2099 {
                            phi_21286_ = 0f;
                            phi_21285_ = 0i;
                            loop {
                                let _e2101 = phi_21286_;
                                let _e2103 = phi_21285_;
                                local_30 = _e2101;
                                if (_e2103 < _e1601) {
                                    let _e2107 = f32((1i << bitcast<u32>(_e2103)));
                                    let _e2112 = (1f - smoothstep((_e2107 * 15f), (_e2107 * 30f), _e167));
                                    if (_e2112 <= 0f) {
                                        phi_33492_ = _e2101;
                                        continue;
                                    }
                                    let _e2114 = vec2((0.5f * _e2107));
                                    let _e2117 = global.member_13;
                                    let _e2121 = ((_e1531 / _e2114) + fract((_e2117.xy / _e2114)));
                                    let _e2125 = vec3<f32>(_e2121.x, _e2121.y, f32(_e2103));
                                    let _e2131 = textureSampleLevel(global_18, global_17, vec2<f32>(_e2125.x, _e2125.y), i32(_e2125.z), 0f);
                                    phi_33492_ = (_e2101 + (_e2131.y * _e2112));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2136 = phi_33492_;
                                    phi_21286_ = _e2136;
                                    phi_21285_ = (_e2103 + 1i);
                                }
                            }
                            let _e2140 = local_30;
                            phi_21288_ = mix(_e2093, _e2140, _e1993.z);
                        }
                        let _e2143 = phi_21288_;
                        let _e2145 = ((_e1645 & 128u) != 0u);
                        phi_5194_ = _e2145;
                        if _e2145 {
                            phi_5194_ = (_e1993.w > 0.0001f);
                        }
                        let _e2149 = phi_5194_;
                        phi_21292_ = _e2143;
                        if _e2149 {
                            phi_21290_ = 0f;
                            phi_21289_ = 0i;
                            loop {
                                let _e2151 = phi_21290_;
                                let _e2153 = phi_21289_;
                                local_31 = _e2151;
                                if (_e2153 < _e1601) {
                                    let _e2157 = f32((1i << bitcast<u32>(_e2153)));
                                    let _e2162 = (1f - smoothstep((_e2157 * 15f), (_e2157 * 30f), _e167));
                                    if (_e2162 <= 0f) {
                                        phi_33493_ = _e2151;
                                        continue;
                                    }
                                    let _e2164 = vec2((0.5f * _e2157));
                                    let _e2167 = global.member_13;
                                    let _e2171 = ((_e1531 / _e2164) + fract((_e2167.xy / _e2164)));
                                    let _e2175 = vec3<f32>(_e2171.x, _e2171.y, f32(_e2153));
                                    let _e2181 = textureSampleLevel(global_20, global_19, vec2<f32>(_e2175.x, _e2175.y), i32(_e2175.z), 0f);
                                    phi_33493_ = (_e2151 + (_e2181.y * _e2162));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2186 = phi_33493_;
                                    phi_21290_ = _e2186;
                                    phi_21289_ = (_e2153 + 1i);
                                }
                            }
                            let _e2190 = local_31;
                            phi_21292_ = mix(_e2143, _e2190, _e1993.w);
                        }
                        let _e2193 = phi_21292_;
                        phi_21291_ = _e2193;
                    }
                    let _e2195 = phi_21291_;
                    let _e2198 = global.member_7[2u];
                    let _e2202 = global.member_7[3u];
                    phi_21472_ = (_e128 + clamp((_e2195 * _e2198), -(_e2202), _e2202));
                    break;
                }
            }
            let _e2207 = phi_21472_;
            let _e2208 = (_e172 - vec2<f32>(0f, 0.35f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e2211 = local_32;
                    let _e7288 = local_120;
                    phi_6885_ = _e7288;
                    if _e2211 {
                        let _e2214 = global.member_7[1u];
                        phi_6885_ = (_e2214 < 0.5f);
                    }
                    let _e2217 = phi_6885_;
                    if _e2217 {
                        let _e2220 = global.member_11[0u];
                        phi_22382_ = _e128;
                        phi_22381_ = 0i;
                        loop {
                            let _e2224 = phi_22382_;
                            let _e2226 = phi_22381_;
                            local_123 = _e2224;
                            if (_e2226 < i32(min(_e2220, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e2228 = (_e2226 * 2i);
                                let _e2231 = global.member_12[_e2228];
                                let _e2235 = global.member_12[(_e2228 + 1i)];
                                let _e2236 = _e2231.xy;
                                let _e2242 = max(_e2231.w, 0.001f);
                                let _e2243 = (6.2831855f / _e2242);
                                let _e2252 = global.member_2[0u];
                                let _e2267 = global.member_14[(_e2226 / 4i)][(_e2226 - (i32(floor((f32(_e2226) / f32(4i)))) * 4i))];
                                phi_22382_ = (_e2224 + (_e2231.z * sin((((_e2243 * dot((_e2236 / vec2(max(length(_e2236), 0.0001f))), _e2208)) + (_e2252 * (_e2243 * (sqrt((1.56131f * _e2242)) * _e2235.y)))) + _e2267))));
                                phi_22381_ = (_e2226 + 1i);
                            }
                        }
                        let _e7361 = local_123;
                        phi_22383_ = _e7361;
                        break;
                    }
                    let _e2276 = global.member_7[1u];
                    let _e2278 = i32(min(_e2276, 16f));
                    phi_21474_ = 0f;
                    phi_21473_ = 0i;
                    loop {
                        let _e2280 = phi_21474_;
                        let _e2282 = phi_21473_;
                        local_33 = _e2280;
                        local_121 = _e2280;
                        local_122 = _e2280;
                        if (_e2282 < _e2278) {
                            let _e2286 = f32((1i << bitcast<u32>(_e2282)));
                            let _e2291 = (1f - smoothstep((_e2286 * 15f), (_e2286 * 30f), _e167));
                            if (_e2291 <= 0f) {
                                phi_33494_ = _e2280;
                                continue;
                            }
                            let _e2293 = vec2((0.5f * _e2286));
                            let _e2296 = global.member_13;
                            let _e2300 = ((_e2208 / _e2293) + fract((_e2296.xy / _e2293)));
                            let _e2304 = vec3<f32>(_e2300.x, _e2300.y, f32(_e2282));
                            let _e2310 = textureSampleLevel(global_22, global_21, vec2<f32>(_e2304.x, _e2304.y), i32(_e2304.z), 0f);
                            phi_33494_ = (_e2280 + (_e2310.y * _e2291));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e2315 = phi_33494_;
                            phi_21474_ = _e2315;
                            phi_21473_ = (_e2282 + 1i);
                        }
                    }
                    let _e2319 = global.member_8[0u];
                    let _e2322 = u32((max(_e2319, 0f) + 0.5f));
                    let _e7358 = local_122;
                    phi_22202_ = _e7358;
                    if (_e2322 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e2325 = (_e2322 == 0u);
                                local_38 = _e2325;
                                if _e2325 {
                                    phi_21482_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e2328 = global.member_10[0u];
                                let _e2331 = min(i32((_e2328 + 0.5f)), 7i);
                                if (_e2331 <= 0i) {
                                    phi_21482_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e2333 = textureDimensions(global_2, 0i);
                                let _e2336 = f32(vec2<i32>(_e2333).x);
                                phi_21475_ = 0i;
                                loop {
                                    let _e2338 = phi_21475_;
                                    phi_21483_ = vec4<f32>();
                                    phi_21478_ = false;
                                    if (_e2338 < 7i) {
                                        if (_e2338 >= _e2331) {
                                            phi_21483_ = vec4<f32>();
                                            phi_21478_ = false;
                                            break;
                                        }
                                        let _e2343 = global.member_9[_e2338];
                                        let _e2349 = ((_e2208 - _e2343.xy) / vec2((_e2343.z * _e2336)));
                                        let _e2351 = all((_e2349 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_7293_ = _e2351;
                                        if _e2351 {
                                            phi_7293_ = all((_e2349 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e2355 = phi_7293_;
                                        if _e2355 {
                                            let _e2359 = vec3<f32>(_e2349.x, _e2349.y, f32(_e2338));
                                            let _e2365 = textureSampleLevel(global_2, global_1, vec2<f32>(_e2359.x, _e2359.y), i32(_e2359.z), 0f);
                                            phi_21483_ = clamp(_e2365, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_21478_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_21475_ = (_e2338 + 1i);
                                    }
                                }
                                let _e2369 = phi_21483_;
                                let _e2371 = phi_21478_;
                                phi_21482_ = _e2369;
                                if _e2371 {
                                    break;
                                }
                                let _e2372 = (_e2331 - 1i);
                                let _e2375 = global.member_9[_e2372];
                                let _e2382 = clamp(((_e2208 - _e2375.xy) / vec2((_e2375.z * _e2336))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e2386 = vec3<f32>(_e2382.x, _e2382.y, f32(_e2372));
                                let _e2392 = textureSampleLevel(global_2, global_1, vec2<f32>(_e2386.x, _e2386.y), i32(_e2386.z), 0f);
                                phi_21482_ = clamp(_e2392, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e2395 = phi_21482_;
                        let _e2397 = ((_e2322 & 1u) != 0u);
                        phi_6907_ = _e2397;
                        if _e2397 {
                            phi_6907_ = (_e2395.x > 0.0001f);
                        }
                        let _e2401 = phi_6907_;
                        let _e7307 = local_121;
                        phi_21818_ = _e7307;
                        if _e2401 {
                            phi_21816_ = 0f;
                            phi_21815_ = 0i;
                            loop {
                                let _e2403 = phi_21816_;
                                let _e2405 = phi_21815_;
                                local_34 = _e2403;
                                if (_e2405 < _e2278) {
                                    let _e2409 = f32((1i << bitcast<u32>(_e2405)));
                                    let _e2414 = (1f - smoothstep((_e2409 * 15f), (_e2409 * 30f), _e167));
                                    if (_e2414 <= 0f) {
                                        phi_33496_ = _e2403;
                                        continue;
                                    }
                                    let _e2416 = vec2((0.5f * _e2409));
                                    let _e2419 = global.member_13;
                                    let _e2423 = ((_e2208 / _e2416) + fract((_e2419.xy / _e2416)));
                                    let _e2427 = vec3<f32>(_e2423.x, _e2423.y, f32(_e2405));
                                    let _e2433 = textureSampleLevel(global_6, global_5, vec2<f32>(_e2427.x, _e2427.y), i32(_e2427.z), 0f);
                                    phi_33496_ = (_e2403 + (_e2433.y * _e2414));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2438 = phi_33496_;
                                    phi_21816_ = _e2438;
                                    phi_21815_ = (_e2405 + 1i);
                                }
                            }
                            let _e2442 = local_33;
                            let _e2444 = local_34;
                            phi_21818_ = mix(_e2442, _e2444, _e2395.x);
                        }
                        let _e2447 = phi_21818_;
                        let _e2449 = ((_e2322 & 2u) != 0u);
                        phi_6925_ = _e2449;
                        if _e2449 {
                            phi_6925_ = (_e2395.y > 0.0001f);
                        }
                        let _e2453 = phi_6925_;
                        phi_21822_ = _e2447;
                        if _e2453 {
                            phi_21820_ = 0f;
                            phi_21819_ = 0i;
                            loop {
                                let _e2455 = phi_21820_;
                                let _e2457 = phi_21819_;
                                local_35 = _e2455;
                                if (_e2457 < _e2278) {
                                    let _e2461 = f32((1i << bitcast<u32>(_e2457)));
                                    let _e2466 = (1f - smoothstep((_e2461 * 15f), (_e2461 * 30f), _e167));
                                    if (_e2466 <= 0f) {
                                        phi_33497_ = _e2455;
                                        continue;
                                    }
                                    let _e2468 = vec2((0.5f * _e2461));
                                    let _e2471 = global.member_13;
                                    let _e2475 = ((_e2208 / _e2468) + fract((_e2471.xy / _e2468)));
                                    let _e2479 = vec3<f32>(_e2475.x, _e2475.y, f32(_e2457));
                                    let _e2485 = textureSampleLevel(global_8, global_7, vec2<f32>(_e2479.x, _e2479.y), i32(_e2479.z), 0f);
                                    phi_33497_ = (_e2455 + (_e2485.y * _e2466));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2490 = phi_33497_;
                                    phi_21820_ = _e2490;
                                    phi_21819_ = (_e2457 + 1i);
                                }
                            }
                            let _e2494 = local_35;
                            phi_21822_ = mix(_e2447, _e2494, _e2395.y);
                        }
                        let _e2497 = phi_21822_;
                        let _e2499 = ((_e2322 & 4u) != 0u);
                        phi_6943_ = _e2499;
                        if _e2499 {
                            phi_6943_ = (_e2395.z > 0.0001f);
                        }
                        let _e2503 = phi_6943_;
                        phi_21826_ = _e2497;
                        if _e2503 {
                            phi_21824_ = 0f;
                            phi_21823_ = 0i;
                            loop {
                                let _e2505 = phi_21824_;
                                let _e2507 = phi_21823_;
                                local_36 = _e2505;
                                if (_e2507 < _e2278) {
                                    let _e2511 = f32((1i << bitcast<u32>(_e2507)));
                                    let _e2516 = (1f - smoothstep((_e2511 * 15f), (_e2511 * 30f), _e167));
                                    if (_e2516 <= 0f) {
                                        phi_33498_ = _e2505;
                                        continue;
                                    }
                                    let _e2518 = vec2((0.5f * _e2511));
                                    let _e2521 = global.member_13;
                                    let _e2525 = ((_e2208 / _e2518) + fract((_e2521.xy / _e2518)));
                                    let _e2529 = vec3<f32>(_e2525.x, _e2525.y, f32(_e2507));
                                    let _e2535 = textureSampleLevel(global_10, global_9, vec2<f32>(_e2529.x, _e2529.y), i32(_e2529.z), 0f);
                                    phi_33498_ = (_e2505 + (_e2535.y * _e2516));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2540 = phi_33498_;
                                    phi_21824_ = _e2540;
                                    phi_21823_ = (_e2507 + 1i);
                                }
                            }
                            let _e2544 = local_36;
                            phi_21826_ = mix(_e2497, _e2544, _e2395.z);
                        }
                        let _e2547 = phi_21826_;
                        let _e2549 = ((_e2322 & 8u) != 0u);
                        phi_6961_ = _e2549;
                        if _e2549 {
                            phi_6961_ = (_e2395.w > 0.0001f);
                        }
                        let _e2553 = phi_6961_;
                        phi_22182_ = _e2547;
                        if _e2553 {
                            phi_21828_ = 0f;
                            phi_21827_ = 0i;
                            loop {
                                let _e2555 = phi_21828_;
                                let _e2557 = phi_21827_;
                                local_37 = _e2555;
                                if (_e2557 < _e2278) {
                                    let _e2561 = f32((1i << bitcast<u32>(_e2557)));
                                    let _e2566 = (1f - smoothstep((_e2561 * 15f), (_e2561 * 30f), _e167));
                                    if (_e2566 <= 0f) {
                                        phi_33499_ = _e2555;
                                        continue;
                                    }
                                    let _e2568 = vec2((0.5f * _e2561));
                                    let _e2571 = global.member_13;
                                    let _e2575 = ((_e2208 / _e2568) + fract((_e2571.xy / _e2568)));
                                    let _e2579 = vec3<f32>(_e2575.x, _e2575.y, f32(_e2557));
                                    let _e2585 = textureSampleLevel(global_12, global_11, vec2<f32>(_e2579.x, _e2579.y), i32(_e2579.z), 0f);
                                    phi_33499_ = (_e2555 + (_e2585.y * _e2566));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2590 = phi_33499_;
                                    phi_21828_ = _e2590;
                                    phi_21827_ = (_e2557 + 1i);
                                }
                            }
                            let _e2594 = local_37;
                            phi_22182_ = mix(_e2547, _e2594, _e2395.w);
                        }
                        let _e2597 = phi_22182_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e2600 = local_38;
                                if _e2600 {
                                    phi_21836_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e2603 = global.member_10[0u];
                                let _e2606 = min(i32((_e2603 + 0.5f)), 7i);
                                if (_e2606 <= 0i) {
                                    phi_21836_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e2608 = textureDimensions(global_2, 0i);
                                let _e2611 = f32(vec2<i32>(_e2608).x);
                                phi_21829_ = 0i;
                                loop {
                                    let _e2613 = phi_21829_;
                                    phi_21837_ = vec4<f32>();
                                    phi_21832_ = false;
                                    if (_e2613 < 7i) {
                                        if (_e2613 >= _e2606) {
                                            phi_21837_ = vec4<f32>();
                                            phi_21832_ = false;
                                            break;
                                        }
                                        let _e2618 = global.member_9[_e2613];
                                        let _e2624 = ((_e2208 - _e2618.xy) / vec2((_e2618.z * _e2611)));
                                        let _e2626 = all((_e2624 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_8020_ = _e2626;
                                        if _e2626 {
                                            phi_8020_ = all((_e2624 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e2630 = phi_8020_;
                                        if _e2630 {
                                            let _e2634 = vec3<f32>(_e2624.x, _e2624.y, f32(_e2613));
                                            let _e2640 = textureSampleLevel(global_4, global_3, vec2<f32>(_e2634.x, _e2634.y), i32(_e2634.z), 0f);
                                            phi_21837_ = clamp(_e2640, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_21832_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_21829_ = (_e2613 + 1i);
                                    }
                                }
                                let _e2644 = phi_21837_;
                                let _e2646 = phi_21832_;
                                phi_21836_ = _e2644;
                                if _e2646 {
                                    break;
                                }
                                let _e2647 = (_e2606 - 1i);
                                let _e2650 = global.member_9[_e2647];
                                let _e2657 = clamp(((_e2208 - _e2650.xy) / vec2((_e2650.z * _e2611))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e2661 = vec3<f32>(_e2657.x, _e2657.y, f32(_e2647));
                                let _e2667 = textureSampleLevel(global_4, global_3, vec2<f32>(_e2661.x, _e2661.y), i32(_e2661.z), 0f);
                                phi_21836_ = clamp(_e2667, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e2670 = phi_21836_;
                        let _e2672 = ((_e2322 & 16u) != 0u);
                        phi_6981_ = _e2672;
                        if _e2672 {
                            phi_6981_ = (_e2670.x > 0.0001f);
                        }
                        let _e2676 = phi_6981_;
                        phi_22191_ = _e2597;
                        if _e2676 {
                            phi_22189_ = 0f;
                            phi_22188_ = 0i;
                            loop {
                                let _e2678 = phi_22189_;
                                let _e2680 = phi_22188_;
                                local_39 = _e2678;
                                if (_e2680 < _e2278) {
                                    let _e2684 = f32((1i << bitcast<u32>(_e2680)));
                                    let _e2689 = (1f - smoothstep((_e2684 * 15f), (_e2684 * 30f), _e167));
                                    if (_e2689 <= 0f) {
                                        phi_33533_ = _e2678;
                                        continue;
                                    }
                                    let _e2691 = vec2((0.5f * _e2684));
                                    let _e2694 = global.member_13;
                                    let _e2698 = ((_e2208 / _e2691) + fract((_e2694.xy / _e2691)));
                                    let _e2702 = vec3<f32>(_e2698.x, _e2698.y, f32(_e2680));
                                    let _e2708 = textureSampleLevel(global_14, global_13, vec2<f32>(_e2702.x, _e2702.y), i32(_e2702.z), 0f);
                                    phi_33533_ = (_e2678 + (_e2708.y * _e2689));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2713 = phi_33533_;
                                    phi_22189_ = _e2713;
                                    phi_22188_ = (_e2680 + 1i);
                                }
                            }
                            let _e2717 = local_39;
                            phi_22191_ = mix(_e2597, _e2717, _e2670.x);
                        }
                        let _e2720 = phi_22191_;
                        let _e2722 = ((_e2322 & 32u) != 0u);
                        phi_6999_ = _e2722;
                        if _e2722 {
                            phi_6999_ = (_e2670.y > 0.0001f);
                        }
                        let _e2726 = phi_6999_;
                        phi_22195_ = _e2720;
                        if _e2726 {
                            phi_22193_ = 0f;
                            phi_22192_ = 0i;
                            loop {
                                let _e2728 = phi_22193_;
                                let _e2730 = phi_22192_;
                                local_40 = _e2728;
                                if (_e2730 < _e2278) {
                                    let _e2734 = f32((1i << bitcast<u32>(_e2730)));
                                    let _e2739 = (1f - smoothstep((_e2734 * 15f), (_e2734 * 30f), _e167));
                                    if (_e2739 <= 0f) {
                                        phi_33534_ = _e2728;
                                        continue;
                                    }
                                    let _e2741 = vec2((0.5f * _e2734));
                                    let _e2744 = global.member_13;
                                    let _e2748 = ((_e2208 / _e2741) + fract((_e2744.xy / _e2741)));
                                    let _e2752 = vec3<f32>(_e2748.x, _e2748.y, f32(_e2730));
                                    let _e2758 = textureSampleLevel(global_16, global_15, vec2<f32>(_e2752.x, _e2752.y), i32(_e2752.z), 0f);
                                    phi_33534_ = (_e2728 + (_e2758.y * _e2739));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2763 = phi_33534_;
                                    phi_22193_ = _e2763;
                                    phi_22192_ = (_e2730 + 1i);
                                }
                            }
                            let _e2767 = local_40;
                            phi_22195_ = mix(_e2720, _e2767, _e2670.y);
                        }
                        let _e2770 = phi_22195_;
                        let _e2772 = ((_e2322 & 64u) != 0u);
                        phi_7017_ = _e2772;
                        if _e2772 {
                            phi_7017_ = (_e2670.z > 0.0001f);
                        }
                        let _e2776 = phi_7017_;
                        phi_22199_ = _e2770;
                        if _e2776 {
                            phi_22197_ = 0f;
                            phi_22196_ = 0i;
                            loop {
                                let _e2778 = phi_22197_;
                                let _e2780 = phi_22196_;
                                local_41 = _e2778;
                                if (_e2780 < _e2278) {
                                    let _e2784 = f32((1i << bitcast<u32>(_e2780)));
                                    let _e2789 = (1f - smoothstep((_e2784 * 15f), (_e2784 * 30f), _e167));
                                    if (_e2789 <= 0f) {
                                        phi_33535_ = _e2778;
                                        continue;
                                    }
                                    let _e2791 = vec2((0.5f * _e2784));
                                    let _e2794 = global.member_13;
                                    let _e2798 = ((_e2208 / _e2791) + fract((_e2794.xy / _e2791)));
                                    let _e2802 = vec3<f32>(_e2798.x, _e2798.y, f32(_e2780));
                                    let _e2808 = textureSampleLevel(global_18, global_17, vec2<f32>(_e2802.x, _e2802.y), i32(_e2802.z), 0f);
                                    phi_33535_ = (_e2778 + (_e2808.y * _e2789));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2813 = phi_33535_;
                                    phi_22197_ = _e2813;
                                    phi_22196_ = (_e2780 + 1i);
                                }
                            }
                            let _e2817 = local_41;
                            phi_22199_ = mix(_e2770, _e2817, _e2670.z);
                        }
                        let _e2820 = phi_22199_;
                        let _e2822 = ((_e2322 & 128u) != 0u);
                        phi_7035_ = _e2822;
                        if _e2822 {
                            phi_7035_ = (_e2670.w > 0.0001f);
                        }
                        let _e2826 = phi_7035_;
                        phi_22203_ = _e2820;
                        if _e2826 {
                            phi_22201_ = 0f;
                            phi_22200_ = 0i;
                            loop {
                                let _e2828 = phi_22201_;
                                let _e2830 = phi_22200_;
                                local_42 = _e2828;
                                if (_e2830 < _e2278) {
                                    let _e2834 = f32((1i << bitcast<u32>(_e2830)));
                                    let _e2839 = (1f - smoothstep((_e2834 * 15f), (_e2834 * 30f), _e167));
                                    if (_e2839 <= 0f) {
                                        phi_33536_ = _e2828;
                                        continue;
                                    }
                                    let _e2841 = vec2((0.5f * _e2834));
                                    let _e2844 = global.member_13;
                                    let _e2848 = ((_e2208 / _e2841) + fract((_e2844.xy / _e2841)));
                                    let _e2852 = vec3<f32>(_e2848.x, _e2848.y, f32(_e2830));
                                    let _e2858 = textureSampleLevel(global_20, global_19, vec2<f32>(_e2852.x, _e2852.y), i32(_e2852.z), 0f);
                                    phi_33536_ = (_e2828 + (_e2858.y * _e2839));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e2863 = phi_33536_;
                                    phi_22201_ = _e2863;
                                    phi_22200_ = (_e2830 + 1i);
                                }
                            }
                            let _e2867 = local_42;
                            phi_22203_ = mix(_e2820, _e2867, _e2670.w);
                        }
                        let _e2870 = phi_22203_;
                        phi_22202_ = _e2870;
                    }
                    let _e2872 = phi_22202_;
                    let _e2875 = global.member_7[2u];
                    let _e2879 = global.member_7[3u];
                    phi_22383_ = (_e128 + clamp((_e2872 * _e2875), -(_e2879), _e2879));
                    break;
                }
            }
            let _e2884 = phi_22383_;
            let _e2885 = (_e172 + vec2<f32>(0f, 0.35f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e2888 = local_43;
                    let _e7365 = local_124;
                    phi_8726_ = _e7365;
                    if _e2888 {
                        let _e2891 = global.member_7[1u];
                        phi_8726_ = (_e2891 < 0.5f);
                    }
                    let _e2894 = phi_8726_;
                    if _e2894 {
                        let _e2897 = global.member_11[0u];
                        phi_23505_ = _e128;
                        phi_23504_ = 0i;
                        loop {
                            let _e2901 = phi_23505_;
                            let _e2903 = phi_23504_;
                            local_127 = _e2901;
                            if (_e2903 < i32(min(_e2897, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e2905 = (_e2903 * 2i);
                                let _e2908 = global.member_12[_e2905];
                                let _e2912 = global.member_12[(_e2905 + 1i)];
                                let _e2913 = _e2908.xy;
                                let _e2919 = max(_e2908.w, 0.001f);
                                let _e2920 = (6.2831855f / _e2919);
                                let _e2929 = global.member_2[0u];
                                let _e2944 = global.member_14[(_e2903 / 4i)][(_e2903 - (i32(floor((f32(_e2903) / f32(4i)))) * 4i))];
                                phi_23505_ = (_e2901 + (_e2908.z * sin((((_e2920 * dot((_e2913 / vec2(max(length(_e2913), 0.0001f))), _e2885)) + (_e2929 * (_e2920 * (sqrt((1.56131f * _e2919)) * _e2912.y)))) + _e2944))));
                                phi_23504_ = (_e2903 + 1i);
                            }
                        }
                        let _e7438 = local_127;
                        phi_23506_ = _e7438;
                        break;
                    }
                    let _e2953 = global.member_7[1u];
                    let _e2955 = i32(min(_e2953, 16f));
                    phi_22385_ = 0f;
                    phi_22384_ = 0i;
                    loop {
                        let _e2957 = phi_22385_;
                        let _e2959 = phi_22384_;
                        local_44 = _e2957;
                        local_125 = _e2957;
                        local_126 = _e2957;
                        if (_e2959 < _e2955) {
                            let _e2963 = f32((1i << bitcast<u32>(_e2959)));
                            let _e2968 = (1f - smoothstep((_e2963 * 15f), (_e2963 * 30f), _e167));
                            if (_e2968 <= 0f) {
                                phi_33537_ = _e2957;
                                continue;
                            }
                            let _e2970 = vec2((0.5f * _e2963));
                            let _e2973 = global.member_13;
                            let _e2977 = ((_e2885 / _e2970) + fract((_e2973.xy / _e2970)));
                            let _e2981 = vec3<f32>(_e2977.x, _e2977.y, f32(_e2959));
                            let _e2987 = textureSampleLevel(global_22, global_21, vec2<f32>(_e2981.x, _e2981.y), i32(_e2981.z), 0f);
                            phi_33537_ = (_e2957 + (_e2987.y * _e2968));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e2992 = phi_33537_;
                            phi_22385_ = _e2992;
                            phi_22384_ = (_e2959 + 1i);
                        }
                    }
                    let _e2996 = global.member_8[0u];
                    let _e2999 = u32((max(_e2996, 0f) + 0.5f));
                    let _e7435 = local_126;
                    phi_23325_ = _e7435;
                    if (_e2999 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e3002 = (_e2999 == 0u);
                                local_49 = _e3002;
                                if _e3002 {
                                    phi_22393_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3005 = global.member_10[0u];
                                let _e3008 = min(i32((_e3005 + 0.5f)), 7i);
                                if (_e3008 <= 0i) {
                                    phi_22393_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3010 = textureDimensions(global_2, 0i);
                                let _e3013 = f32(vec2<i32>(_e3010).x);
                                phi_22386_ = 0i;
                                loop {
                                    let _e3015 = phi_22386_;
                                    phi_22394_ = vec4<f32>();
                                    phi_22389_ = false;
                                    if (_e3015 < 7i) {
                                        if (_e3015 >= _e3008) {
                                            phi_22394_ = vec4<f32>();
                                            phi_22389_ = false;
                                            break;
                                        }
                                        let _e3020 = global.member_9[_e3015];
                                        let _e3026 = ((_e2885 - _e3020.xy) / vec2((_e3020.z * _e3013)));
                                        let _e3028 = all((_e3026 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_9134_ = _e3028;
                                        if _e3028 {
                                            phi_9134_ = all((_e3026 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e3032 = phi_9134_;
                                        if _e3032 {
                                            let _e3036 = vec3<f32>(_e3026.x, _e3026.y, f32(_e3015));
                                            let _e3042 = textureSampleLevel(global_2, global_1, vec2<f32>(_e3036.x, _e3036.y), i32(_e3036.z), 0f);
                                            phi_22394_ = clamp(_e3042, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_22389_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_22386_ = (_e3015 + 1i);
                                    }
                                }
                                let _e3046 = phi_22394_;
                                let _e3048 = phi_22389_;
                                phi_22393_ = _e3046;
                                if _e3048 {
                                    break;
                                }
                                let _e3049 = (_e3008 - 1i);
                                let _e3052 = global.member_9[_e3049];
                                let _e3059 = clamp(((_e2885 - _e3052.xy) / vec2((_e3052.z * _e3013))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e3063 = vec3<f32>(_e3059.x, _e3059.y, f32(_e3049));
                                let _e3069 = textureSampleLevel(global_2, global_1, vec2<f32>(_e3063.x, _e3063.y), i32(_e3063.z), 0f);
                                phi_22393_ = clamp(_e3069, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e3072 = phi_22393_;
                        let _e3074 = ((_e2999 & 1u) != 0u);
                        phi_8748_ = _e3074;
                        if _e3074 {
                            phi_8748_ = (_e3072.x > 0.0001f);
                        }
                        let _e3078 = phi_8748_;
                        let _e7384 = local_125;
                        phi_22835_ = _e7384;
                        if _e3078 {
                            phi_22833_ = 0f;
                            phi_22832_ = 0i;
                            loop {
                                let _e3080 = phi_22833_;
                                let _e3082 = phi_22832_;
                                local_45 = _e3080;
                                if (_e3082 < _e2955) {
                                    let _e3086 = f32((1i << bitcast<u32>(_e3082)));
                                    let _e3091 = (1f - smoothstep((_e3086 * 15f), (_e3086 * 30f), _e167));
                                    if (_e3091 <= 0f) {
                                        phi_33539_ = _e3080;
                                        continue;
                                    }
                                    let _e3093 = vec2((0.5f * _e3086));
                                    let _e3096 = global.member_13;
                                    let _e3100 = ((_e2885 / _e3093) + fract((_e3096.xy / _e3093)));
                                    let _e3104 = vec3<f32>(_e3100.x, _e3100.y, f32(_e3082));
                                    let _e3110 = textureSampleLevel(global_6, global_5, vec2<f32>(_e3104.x, _e3104.y), i32(_e3104.z), 0f);
                                    phi_33539_ = (_e3080 + (_e3110.y * _e3091));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3115 = phi_33539_;
                                    phi_22833_ = _e3115;
                                    phi_22832_ = (_e3082 + 1i);
                                }
                            }
                            let _e3119 = local_44;
                            let _e3121 = local_45;
                            phi_22835_ = mix(_e3119, _e3121, _e3072.x);
                        }
                        let _e3124 = phi_22835_;
                        let _e3126 = ((_e2999 & 2u) != 0u);
                        phi_8766_ = _e3126;
                        if _e3126 {
                            phi_8766_ = (_e3072.y > 0.0001f);
                        }
                        let _e3130 = phi_8766_;
                        phi_22839_ = _e3124;
                        if _e3130 {
                            phi_22837_ = 0f;
                            phi_22836_ = 0i;
                            loop {
                                let _e3132 = phi_22837_;
                                let _e3134 = phi_22836_;
                                local_46 = _e3132;
                                if (_e3134 < _e2955) {
                                    let _e3138 = f32((1i << bitcast<u32>(_e3134)));
                                    let _e3143 = (1f - smoothstep((_e3138 * 15f), (_e3138 * 30f), _e167));
                                    if (_e3143 <= 0f) {
                                        phi_33540_ = _e3132;
                                        continue;
                                    }
                                    let _e3145 = vec2((0.5f * _e3138));
                                    let _e3148 = global.member_13;
                                    let _e3152 = ((_e2885 / _e3145) + fract((_e3148.xy / _e3145)));
                                    let _e3156 = vec3<f32>(_e3152.x, _e3152.y, f32(_e3134));
                                    let _e3162 = textureSampleLevel(global_8, global_7, vec2<f32>(_e3156.x, _e3156.y), i32(_e3156.z), 0f);
                                    phi_33540_ = (_e3132 + (_e3162.y * _e3143));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3167 = phi_33540_;
                                    phi_22837_ = _e3167;
                                    phi_22836_ = (_e3134 + 1i);
                                }
                            }
                            let _e3171 = local_46;
                            phi_22839_ = mix(_e3124, _e3171, _e3072.y);
                        }
                        let _e3174 = phi_22839_;
                        let _e3176 = ((_e2999 & 4u) != 0u);
                        phi_8784_ = _e3176;
                        if _e3176 {
                            phi_8784_ = (_e3072.z > 0.0001f);
                        }
                        let _e3180 = phi_8784_;
                        phi_22843_ = _e3174;
                        if _e3180 {
                            phi_22841_ = 0f;
                            phi_22840_ = 0i;
                            loop {
                                let _e3182 = phi_22841_;
                                let _e3184 = phi_22840_;
                                local_47 = _e3182;
                                if (_e3184 < _e2955) {
                                    let _e3188 = f32((1i << bitcast<u32>(_e3184)));
                                    let _e3193 = (1f - smoothstep((_e3188 * 15f), (_e3188 * 30f), _e167));
                                    if (_e3193 <= 0f) {
                                        phi_33541_ = _e3182;
                                        continue;
                                    }
                                    let _e3195 = vec2((0.5f * _e3188));
                                    let _e3198 = global.member_13;
                                    let _e3202 = ((_e2885 / _e3195) + fract((_e3198.xy / _e3195)));
                                    let _e3206 = vec3<f32>(_e3202.x, _e3202.y, f32(_e3184));
                                    let _e3212 = textureSampleLevel(global_10, global_9, vec2<f32>(_e3206.x, _e3206.y), i32(_e3206.z), 0f);
                                    phi_33541_ = (_e3182 + (_e3212.y * _e3193));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3217 = phi_33541_;
                                    phi_22841_ = _e3217;
                                    phi_22840_ = (_e3184 + 1i);
                                }
                            }
                            let _e3221 = local_47;
                            phi_22843_ = mix(_e3174, _e3221, _e3072.z);
                        }
                        let _e3224 = phi_22843_;
                        let _e3226 = ((_e2999 & 8u) != 0u);
                        phi_8802_ = _e3226;
                        if _e3226 {
                            phi_8802_ = (_e3072.w > 0.0001f);
                        }
                        let _e3230 = phi_8802_;
                        phi_23305_ = _e3224;
                        if _e3230 {
                            phi_22845_ = 0f;
                            phi_22844_ = 0i;
                            loop {
                                let _e3232 = phi_22845_;
                                let _e3234 = phi_22844_;
                                local_48 = _e3232;
                                if (_e3234 < _e2955) {
                                    let _e3238 = f32((1i << bitcast<u32>(_e3234)));
                                    let _e3243 = (1f - smoothstep((_e3238 * 15f), (_e3238 * 30f), _e167));
                                    if (_e3243 <= 0f) {
                                        phi_33542_ = _e3232;
                                        continue;
                                    }
                                    let _e3245 = vec2((0.5f * _e3238));
                                    let _e3248 = global.member_13;
                                    let _e3252 = ((_e2885 / _e3245) + fract((_e3248.xy / _e3245)));
                                    let _e3256 = vec3<f32>(_e3252.x, _e3252.y, f32(_e3234));
                                    let _e3262 = textureSampleLevel(global_12, global_11, vec2<f32>(_e3256.x, _e3256.y), i32(_e3256.z), 0f);
                                    phi_33542_ = (_e3232 + (_e3262.y * _e3243));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3267 = phi_33542_;
                                    phi_22845_ = _e3267;
                                    phi_22844_ = (_e3234 + 1i);
                                }
                            }
                            let _e3271 = local_48;
                            phi_23305_ = mix(_e3224, _e3271, _e3072.w);
                        }
                        let _e3274 = phi_23305_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e3277 = local_49;
                                if _e3277 {
                                    phi_22853_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3280 = global.member_10[0u];
                                let _e3283 = min(i32((_e3280 + 0.5f)), 7i);
                                if (_e3283 <= 0i) {
                                    phi_22853_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3285 = textureDimensions(global_2, 0i);
                                let _e3288 = f32(vec2<i32>(_e3285).x);
                                phi_22846_ = 0i;
                                loop {
                                    let _e3290 = phi_22846_;
                                    phi_22854_ = vec4<f32>();
                                    phi_22849_ = false;
                                    if (_e3290 < 7i) {
                                        if (_e3290 >= _e3283) {
                                            phi_22854_ = vec4<f32>();
                                            phi_22849_ = false;
                                            break;
                                        }
                                        let _e3295 = global.member_9[_e3290];
                                        let _e3301 = ((_e2885 - _e3295.xy) / vec2((_e3295.z * _e3288)));
                                        let _e3303 = all((_e3301 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_9861_ = _e3303;
                                        if _e3303 {
                                            phi_9861_ = all((_e3301 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e3307 = phi_9861_;
                                        if _e3307 {
                                            let _e3311 = vec3<f32>(_e3301.x, _e3301.y, f32(_e3290));
                                            let _e3317 = textureSampleLevel(global_4, global_3, vec2<f32>(_e3311.x, _e3311.y), i32(_e3311.z), 0f);
                                            phi_22854_ = clamp(_e3317, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_22849_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_22846_ = (_e3290 + 1i);
                                    }
                                }
                                let _e3321 = phi_22854_;
                                let _e3323 = phi_22849_;
                                phi_22853_ = _e3321;
                                if _e3323 {
                                    break;
                                }
                                let _e3324 = (_e3283 - 1i);
                                let _e3327 = global.member_9[_e3324];
                                let _e3334 = clamp(((_e2885 - _e3327.xy) / vec2((_e3327.z * _e3288))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e3338 = vec3<f32>(_e3334.x, _e3334.y, f32(_e3324));
                                let _e3344 = textureSampleLevel(global_4, global_3, vec2<f32>(_e3338.x, _e3338.y), i32(_e3338.z), 0f);
                                phi_22853_ = clamp(_e3344, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e3347 = phi_22853_;
                        let _e3349 = ((_e2999 & 16u) != 0u);
                        phi_8822_ = _e3349;
                        if _e3349 {
                            phi_8822_ = (_e3347.x > 0.0001f);
                        }
                        let _e3353 = phi_8822_;
                        phi_23314_ = _e3274;
                        if _e3353 {
                            phi_23312_ = 0f;
                            phi_23311_ = 0i;
                            loop {
                                let _e3355 = phi_23312_;
                                let _e3357 = phi_23311_;
                                local_50 = _e3355;
                                if (_e3357 < _e2955) {
                                    let _e3361 = f32((1i << bitcast<u32>(_e3357)));
                                    let _e3366 = (1f - smoothstep((_e3361 * 15f), (_e3361 * 30f), _e167));
                                    if (_e3366 <= 0f) {
                                        phi_33576_ = _e3355;
                                        continue;
                                    }
                                    let _e3368 = vec2((0.5f * _e3361));
                                    let _e3371 = global.member_13;
                                    let _e3375 = ((_e2885 / _e3368) + fract((_e3371.xy / _e3368)));
                                    let _e3379 = vec3<f32>(_e3375.x, _e3375.y, f32(_e3357));
                                    let _e3385 = textureSampleLevel(global_14, global_13, vec2<f32>(_e3379.x, _e3379.y), i32(_e3379.z), 0f);
                                    phi_33576_ = (_e3355 + (_e3385.y * _e3366));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3390 = phi_33576_;
                                    phi_23312_ = _e3390;
                                    phi_23311_ = (_e3357 + 1i);
                                }
                            }
                            let _e3394 = local_50;
                            phi_23314_ = mix(_e3274, _e3394, _e3347.x);
                        }
                        let _e3397 = phi_23314_;
                        let _e3399 = ((_e2999 & 32u) != 0u);
                        phi_8840_ = _e3399;
                        if _e3399 {
                            phi_8840_ = (_e3347.y > 0.0001f);
                        }
                        let _e3403 = phi_8840_;
                        phi_23318_ = _e3397;
                        if _e3403 {
                            phi_23316_ = 0f;
                            phi_23315_ = 0i;
                            loop {
                                let _e3405 = phi_23316_;
                                let _e3407 = phi_23315_;
                                local_51 = _e3405;
                                if (_e3407 < _e2955) {
                                    let _e3411 = f32((1i << bitcast<u32>(_e3407)));
                                    let _e3416 = (1f - smoothstep((_e3411 * 15f), (_e3411 * 30f), _e167));
                                    if (_e3416 <= 0f) {
                                        phi_33577_ = _e3405;
                                        continue;
                                    }
                                    let _e3418 = vec2((0.5f * _e3411));
                                    let _e3421 = global.member_13;
                                    let _e3425 = ((_e2885 / _e3418) + fract((_e3421.xy / _e3418)));
                                    let _e3429 = vec3<f32>(_e3425.x, _e3425.y, f32(_e3407));
                                    let _e3435 = textureSampleLevel(global_16, global_15, vec2<f32>(_e3429.x, _e3429.y), i32(_e3429.z), 0f);
                                    phi_33577_ = (_e3405 + (_e3435.y * _e3416));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3440 = phi_33577_;
                                    phi_23316_ = _e3440;
                                    phi_23315_ = (_e3407 + 1i);
                                }
                            }
                            let _e3444 = local_51;
                            phi_23318_ = mix(_e3397, _e3444, _e3347.y);
                        }
                        let _e3447 = phi_23318_;
                        let _e3449 = ((_e2999 & 64u) != 0u);
                        phi_8858_ = _e3449;
                        if _e3449 {
                            phi_8858_ = (_e3347.z > 0.0001f);
                        }
                        let _e3453 = phi_8858_;
                        phi_23322_ = _e3447;
                        if _e3453 {
                            phi_23320_ = 0f;
                            phi_23319_ = 0i;
                            loop {
                                let _e3455 = phi_23320_;
                                let _e3457 = phi_23319_;
                                local_52 = _e3455;
                                if (_e3457 < _e2955) {
                                    let _e3461 = f32((1i << bitcast<u32>(_e3457)));
                                    let _e3466 = (1f - smoothstep((_e3461 * 15f), (_e3461 * 30f), _e167));
                                    if (_e3466 <= 0f) {
                                        phi_33578_ = _e3455;
                                        continue;
                                    }
                                    let _e3468 = vec2((0.5f * _e3461));
                                    let _e3471 = global.member_13;
                                    let _e3475 = ((_e2885 / _e3468) + fract((_e3471.xy / _e3468)));
                                    let _e3479 = vec3<f32>(_e3475.x, _e3475.y, f32(_e3457));
                                    let _e3485 = textureSampleLevel(global_18, global_17, vec2<f32>(_e3479.x, _e3479.y), i32(_e3479.z), 0f);
                                    phi_33578_ = (_e3455 + (_e3485.y * _e3466));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3490 = phi_33578_;
                                    phi_23320_ = _e3490;
                                    phi_23319_ = (_e3457 + 1i);
                                }
                            }
                            let _e3494 = local_52;
                            phi_23322_ = mix(_e3447, _e3494, _e3347.z);
                        }
                        let _e3497 = phi_23322_;
                        let _e3499 = ((_e2999 & 128u) != 0u);
                        phi_8876_ = _e3499;
                        if _e3499 {
                            phi_8876_ = (_e3347.w > 0.0001f);
                        }
                        let _e3503 = phi_8876_;
                        phi_23326_ = _e3497;
                        if _e3503 {
                            phi_23324_ = 0f;
                            phi_23323_ = 0i;
                            loop {
                                let _e3505 = phi_23324_;
                                let _e3507 = phi_23323_;
                                local_53 = _e3505;
                                if (_e3507 < _e2955) {
                                    let _e3511 = f32((1i << bitcast<u32>(_e3507)));
                                    let _e3516 = (1f - smoothstep((_e3511 * 15f), (_e3511 * 30f), _e167));
                                    if (_e3516 <= 0f) {
                                        phi_33579_ = _e3505;
                                        continue;
                                    }
                                    let _e3518 = vec2((0.5f * _e3511));
                                    let _e3521 = global.member_13;
                                    let _e3525 = ((_e2885 / _e3518) + fract((_e3521.xy / _e3518)));
                                    let _e3529 = vec3<f32>(_e3525.x, _e3525.y, f32(_e3507));
                                    let _e3535 = textureSampleLevel(global_20, global_19, vec2<f32>(_e3529.x, _e3529.y), i32(_e3529.z), 0f);
                                    phi_33579_ = (_e3505 + (_e3535.y * _e3516));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3540 = phi_33579_;
                                    phi_23324_ = _e3540;
                                    phi_23323_ = (_e3507 + 1i);
                                }
                            }
                            let _e3544 = local_53;
                            phi_23326_ = mix(_e3497, _e3544, _e3347.w);
                        }
                        let _e3547 = phi_23326_;
                        phi_23325_ = _e3547;
                    }
                    let _e3549 = phi_23325_;
                    let _e3552 = global.member_7[2u];
                    let _e3556 = global.member_7[3u];
                    phi_23506_ = (_e128 + clamp((_e3549 * _e3552), -(_e3556), _e3556));
                    break;
                }
            }
            let _e3561 = phi_23506_;
            let _e3566 = -(_e171);
            let _e3567 = reflect(_e3566, normalize(vec3<f32>((_e1530 - _e2207), 0.7f, (_e2884 - _e3561))));
            let _e3571 = global.member_4[3u];
            let _e3577 = (_e172 - ((_e3567.xz * max((_e122.y - _e851), 0f)) / vec2(max(_e3567.y, _e3571))));
            switch bitcast<i32>(0u) {
                default: {
                    let _e3580 = local_54;
                    let _e7442 = local_128;
                    phi_10567_ = _e7442;
                    if _e3580 {
                        let _e3583 = global.member_7[1u];
                        phi_10567_ = (_e3583 < 0.5f);
                    }
                    let _e3586 = phi_10567_;
                    if _e3586 {
                        let _e3589 = global.member_11[0u];
                        phi_24840_ = _e128;
                        phi_24839_ = 0i;
                        loop {
                            let _e3593 = phi_24840_;
                            let _e3595 = phi_24839_;
                            local_131 = _e3593;
                            if (_e3595 < i32(min(_e3589, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e3597 = (_e3595 * 2i);
                                let _e3600 = global.member_12[_e3597];
                                let _e3604 = global.member_12[(_e3597 + 1i)];
                                let _e3605 = _e3600.xy;
                                let _e3611 = max(_e3600.w, 0.001f);
                                let _e3612 = (6.2831855f / _e3611);
                                let _e3621 = global.member_2[0u];
                                let _e3636 = global.member_14[(_e3595 / 4i)][(_e3595 - (i32(floor((f32(_e3595) / f32(4i)))) * 4i))];
                                phi_24840_ = (_e3593 + (_e3600.z * sin((((_e3612 * dot((_e3605 / vec2(max(length(_e3605), 0.0001f))), _e3577)) + (_e3621 * (_e3612 * (sqrt((1.56131f * _e3611)) * _e3604.y)))) + _e3636))));
                                phi_24839_ = (_e3595 + 1i);
                            }
                        }
                        let _e7515 = local_131;
                        phi_24841_ = _e7515;
                        break;
                    }
                    let _e3645 = global.member_7[1u];
                    let _e3647 = i32(min(_e3645, 16f));
                    phi_23508_ = 0f;
                    phi_23507_ = 0i;
                    loop {
                        let _e3649 = phi_23508_;
                        let _e3651 = phi_23507_;
                        local_55 = _e3649;
                        local_129 = _e3649;
                        local_130 = _e3649;
                        if (_e3651 < _e3647) {
                            let _e3655 = f32((1i << bitcast<u32>(_e3651)));
                            let _e3660 = (1f - smoothstep((_e3655 * 15f), (_e3655 * 30f), _e167));
                            if (_e3660 <= 0f) {
                                phi_33580_ = _e3649;
                                continue;
                            }
                            let _e3662 = vec2((0.5f * _e3655));
                            let _e3665 = global.member_13;
                            let _e3669 = ((_e3577 / _e3662) + fract((_e3665.xy / _e3662)));
                            let _e3673 = vec3<f32>(_e3669.x, _e3669.y, f32(_e3651));
                            let _e3679 = textureSampleLevel(global_22, global_21, vec2<f32>(_e3673.x, _e3673.y), i32(_e3673.z), 0f);
                            phi_33580_ = (_e3649 + (_e3679.y * _e3660));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e3684 = phi_33580_;
                            phi_23508_ = _e3684;
                            phi_23507_ = (_e3651 + 1i);
                        }
                    }
                    let _e3688 = global.member_8[0u];
                    let _e3691 = u32((max(_e3688, 0f) + 0.5f));
                    let _e7512 = local_130;
                    phi_24660_ = _e7512;
                    if (_e3691 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e3694 = (_e3691 == 0u);
                                local_60 = _e3694;
                                if _e3694 {
                                    phi_23516_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3697 = global.member_10[0u];
                                let _e3700 = min(i32((_e3697 + 0.5f)), 7i);
                                if (_e3700 <= 0i) {
                                    phi_23516_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3702 = textureDimensions(global_2, 0i);
                                let _e3705 = f32(vec2<i32>(_e3702).x);
                                phi_23509_ = 0i;
                                loop {
                                    let _e3707 = phi_23509_;
                                    phi_23517_ = vec4<f32>();
                                    phi_23512_ = false;
                                    if (_e3707 < 7i) {
                                        if (_e3707 >= _e3700) {
                                            phi_23517_ = vec4<f32>();
                                            phi_23512_ = false;
                                            break;
                                        }
                                        let _e3712 = global.member_9[_e3707];
                                        let _e3718 = ((_e3577 - _e3712.xy) / vec2((_e3712.z * _e3705)));
                                        let _e3720 = all((_e3718 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_10975_ = _e3720;
                                        if _e3720 {
                                            phi_10975_ = all((_e3718 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e3724 = phi_10975_;
                                        if _e3724 {
                                            let _e3728 = vec3<f32>(_e3718.x, _e3718.y, f32(_e3707));
                                            let _e3734 = textureSampleLevel(global_2, global_1, vec2<f32>(_e3728.x, _e3728.y), i32(_e3728.z), 0f);
                                            phi_23517_ = clamp(_e3734, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_23512_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_23509_ = (_e3707 + 1i);
                                    }
                                }
                                let _e3738 = phi_23517_;
                                let _e3740 = phi_23512_;
                                phi_23516_ = _e3738;
                                if _e3740 {
                                    break;
                                }
                                let _e3741 = (_e3700 - 1i);
                                let _e3744 = global.member_9[_e3741];
                                let _e3751 = clamp(((_e3577 - _e3744.xy) / vec2((_e3744.z * _e3705))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e3755 = vec3<f32>(_e3751.x, _e3751.y, f32(_e3741));
                                let _e3761 = textureSampleLevel(global_2, global_1, vec2<f32>(_e3755.x, _e3755.y), i32(_e3755.z), 0f);
                                phi_23516_ = clamp(_e3761, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e3764 = phi_23516_;
                        let _e3766 = ((_e3691 & 1u) != 0u);
                        phi_10589_ = _e3766;
                        if _e3766 {
                            phi_10589_ = (_e3764.x > 0.0001f);
                        }
                        let _e3770 = phi_10589_;
                        let _e7461 = local_129;
                        phi_24064_ = _e7461;
                        if _e3770 {
                            phi_24062_ = 0f;
                            phi_24061_ = 0i;
                            loop {
                                let _e3772 = phi_24062_;
                                let _e3774 = phi_24061_;
                                local_56 = _e3772;
                                if (_e3774 < _e3647) {
                                    let _e3778 = f32((1i << bitcast<u32>(_e3774)));
                                    let _e3783 = (1f - smoothstep((_e3778 * 15f), (_e3778 * 30f), _e167));
                                    if (_e3783 <= 0f) {
                                        phi_33582_ = _e3772;
                                        continue;
                                    }
                                    let _e3785 = vec2((0.5f * _e3778));
                                    let _e3788 = global.member_13;
                                    let _e3792 = ((_e3577 / _e3785) + fract((_e3788.xy / _e3785)));
                                    let _e3796 = vec3<f32>(_e3792.x, _e3792.y, f32(_e3774));
                                    let _e3802 = textureSampleLevel(global_6, global_5, vec2<f32>(_e3796.x, _e3796.y), i32(_e3796.z), 0f);
                                    phi_33582_ = (_e3772 + (_e3802.y * _e3783));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3807 = phi_33582_;
                                    phi_24062_ = _e3807;
                                    phi_24061_ = (_e3774 + 1i);
                                }
                            }
                            let _e3811 = local_55;
                            let _e3813 = local_56;
                            phi_24064_ = mix(_e3811, _e3813, _e3764.x);
                        }
                        let _e3816 = phi_24064_;
                        let _e3818 = ((_e3691 & 2u) != 0u);
                        phi_10607_ = _e3818;
                        if _e3818 {
                            phi_10607_ = (_e3764.y > 0.0001f);
                        }
                        let _e3822 = phi_10607_;
                        phi_24068_ = _e3816;
                        if _e3822 {
                            phi_24066_ = 0f;
                            phi_24065_ = 0i;
                            loop {
                                let _e3824 = phi_24066_;
                                let _e3826 = phi_24065_;
                                local_57 = _e3824;
                                if (_e3826 < _e3647) {
                                    let _e3830 = f32((1i << bitcast<u32>(_e3826)));
                                    let _e3835 = (1f - smoothstep((_e3830 * 15f), (_e3830 * 30f), _e167));
                                    if (_e3835 <= 0f) {
                                        phi_33583_ = _e3824;
                                        continue;
                                    }
                                    let _e3837 = vec2((0.5f * _e3830));
                                    let _e3840 = global.member_13;
                                    let _e3844 = ((_e3577 / _e3837) + fract((_e3840.xy / _e3837)));
                                    let _e3848 = vec3<f32>(_e3844.x, _e3844.y, f32(_e3826));
                                    let _e3854 = textureSampleLevel(global_8, global_7, vec2<f32>(_e3848.x, _e3848.y), i32(_e3848.z), 0f);
                                    phi_33583_ = (_e3824 + (_e3854.y * _e3835));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3859 = phi_33583_;
                                    phi_24066_ = _e3859;
                                    phi_24065_ = (_e3826 + 1i);
                                }
                            }
                            let _e3863 = local_57;
                            phi_24068_ = mix(_e3816, _e3863, _e3764.y);
                        }
                        let _e3866 = phi_24068_;
                        let _e3868 = ((_e3691 & 4u) != 0u);
                        phi_10625_ = _e3868;
                        if _e3868 {
                            phi_10625_ = (_e3764.z > 0.0001f);
                        }
                        let _e3872 = phi_10625_;
                        phi_24072_ = _e3866;
                        if _e3872 {
                            phi_24070_ = 0f;
                            phi_24069_ = 0i;
                            loop {
                                let _e3874 = phi_24070_;
                                let _e3876 = phi_24069_;
                                local_58 = _e3874;
                                if (_e3876 < _e3647) {
                                    let _e3880 = f32((1i << bitcast<u32>(_e3876)));
                                    let _e3885 = (1f - smoothstep((_e3880 * 15f), (_e3880 * 30f), _e167));
                                    if (_e3885 <= 0f) {
                                        phi_33584_ = _e3874;
                                        continue;
                                    }
                                    let _e3887 = vec2((0.5f * _e3880));
                                    let _e3890 = global.member_13;
                                    let _e3894 = ((_e3577 / _e3887) + fract((_e3890.xy / _e3887)));
                                    let _e3898 = vec3<f32>(_e3894.x, _e3894.y, f32(_e3876));
                                    let _e3904 = textureSampleLevel(global_10, global_9, vec2<f32>(_e3898.x, _e3898.y), i32(_e3898.z), 0f);
                                    phi_33584_ = (_e3874 + (_e3904.y * _e3885));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3909 = phi_33584_;
                                    phi_24070_ = _e3909;
                                    phi_24069_ = (_e3876 + 1i);
                                }
                            }
                            let _e3913 = local_58;
                            phi_24072_ = mix(_e3866, _e3913, _e3764.z);
                        }
                        let _e3916 = phi_24072_;
                        let _e3918 = ((_e3691 & 8u) != 0u);
                        phi_10643_ = _e3918;
                        if _e3918 {
                            phi_10643_ = (_e3764.w > 0.0001f);
                        }
                        let _e3922 = phi_10643_;
                        phi_24640_ = _e3916;
                        if _e3922 {
                            phi_24074_ = 0f;
                            phi_24073_ = 0i;
                            loop {
                                let _e3924 = phi_24074_;
                                let _e3926 = phi_24073_;
                                local_59 = _e3924;
                                if (_e3926 < _e3647) {
                                    let _e3930 = f32((1i << bitcast<u32>(_e3926)));
                                    let _e3935 = (1f - smoothstep((_e3930 * 15f), (_e3930 * 30f), _e167));
                                    if (_e3935 <= 0f) {
                                        phi_33585_ = _e3924;
                                        continue;
                                    }
                                    let _e3937 = vec2((0.5f * _e3930));
                                    let _e3940 = global.member_13;
                                    let _e3944 = ((_e3577 / _e3937) + fract((_e3940.xy / _e3937)));
                                    let _e3948 = vec3<f32>(_e3944.x, _e3944.y, f32(_e3926));
                                    let _e3954 = textureSampleLevel(global_12, global_11, vec2<f32>(_e3948.x, _e3948.y), i32(_e3948.z), 0f);
                                    phi_33585_ = (_e3924 + (_e3954.y * _e3935));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e3959 = phi_33585_;
                                    phi_24074_ = _e3959;
                                    phi_24073_ = (_e3926 + 1i);
                                }
                            }
                            let _e3963 = local_59;
                            phi_24640_ = mix(_e3916, _e3963, _e3764.w);
                        }
                        let _e3966 = phi_24640_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e3969 = local_60;
                                if _e3969 {
                                    phi_24082_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3972 = global.member_10[0u];
                                let _e3975 = min(i32((_e3972 + 0.5f)), 7i);
                                if (_e3975 <= 0i) {
                                    phi_24082_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e3977 = textureDimensions(global_2, 0i);
                                let _e3980 = f32(vec2<i32>(_e3977).x);
                                phi_24075_ = 0i;
                                loop {
                                    let _e3982 = phi_24075_;
                                    phi_24083_ = vec4<f32>();
                                    phi_24078_ = false;
                                    if (_e3982 < 7i) {
                                        if (_e3982 >= _e3975) {
                                            phi_24083_ = vec4<f32>();
                                            phi_24078_ = false;
                                            break;
                                        }
                                        let _e3987 = global.member_9[_e3982];
                                        let _e3993 = ((_e3577 - _e3987.xy) / vec2((_e3987.z * _e3980)));
                                        let _e3995 = all((_e3993 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_11702_ = _e3995;
                                        if _e3995 {
                                            phi_11702_ = all((_e3993 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e3999 = phi_11702_;
                                        if _e3999 {
                                            let _e4003 = vec3<f32>(_e3993.x, _e3993.y, f32(_e3982));
                                            let _e4009 = textureSampleLevel(global_4, global_3, vec2<f32>(_e4003.x, _e4003.y), i32(_e4003.z), 0f);
                                            phi_24083_ = clamp(_e4009, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_24078_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_24075_ = (_e3982 + 1i);
                                    }
                                }
                                let _e4013 = phi_24083_;
                                let _e4015 = phi_24078_;
                                phi_24082_ = _e4013;
                                if _e4015 {
                                    break;
                                }
                                let _e4016 = (_e3975 - 1i);
                                let _e4019 = global.member_9[_e4016];
                                let _e4026 = clamp(((_e3577 - _e4019.xy) / vec2((_e4019.z * _e3980))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e4030 = vec3<f32>(_e4026.x, _e4026.y, f32(_e4016));
                                let _e4036 = textureSampleLevel(global_4, global_3, vec2<f32>(_e4030.x, _e4030.y), i32(_e4030.z), 0f);
                                phi_24082_ = clamp(_e4036, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e4039 = phi_24082_;
                        let _e4041 = ((_e3691 & 16u) != 0u);
                        phi_10663_ = _e4041;
                        if _e4041 {
                            phi_10663_ = (_e4039.x > 0.0001f);
                        }
                        let _e4045 = phi_10663_;
                        phi_24649_ = _e3966;
                        if _e4045 {
                            phi_24647_ = 0f;
                            phi_24646_ = 0i;
                            loop {
                                let _e4047 = phi_24647_;
                                let _e4049 = phi_24646_;
                                local_61 = _e4047;
                                if (_e4049 < _e3647) {
                                    let _e4053 = f32((1i << bitcast<u32>(_e4049)));
                                    let _e4058 = (1f - smoothstep((_e4053 * 15f), (_e4053 * 30f), _e167));
                                    if (_e4058 <= 0f) {
                                        phi_33619_ = _e4047;
                                        continue;
                                    }
                                    let _e4060 = vec2((0.5f * _e4053));
                                    let _e4063 = global.member_13;
                                    let _e4067 = ((_e3577 / _e4060) + fract((_e4063.xy / _e4060)));
                                    let _e4071 = vec3<f32>(_e4067.x, _e4067.y, f32(_e4049));
                                    let _e4077 = textureSampleLevel(global_14, global_13, vec2<f32>(_e4071.x, _e4071.y), i32(_e4071.z), 0f);
                                    phi_33619_ = (_e4047 + (_e4077.y * _e4058));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4082 = phi_33619_;
                                    phi_24647_ = _e4082;
                                    phi_24646_ = (_e4049 + 1i);
                                }
                            }
                            let _e4086 = local_61;
                            phi_24649_ = mix(_e3966, _e4086, _e4039.x);
                        }
                        let _e4089 = phi_24649_;
                        let _e4091 = ((_e3691 & 32u) != 0u);
                        phi_10681_ = _e4091;
                        if _e4091 {
                            phi_10681_ = (_e4039.y > 0.0001f);
                        }
                        let _e4095 = phi_10681_;
                        phi_24653_ = _e4089;
                        if _e4095 {
                            phi_24651_ = 0f;
                            phi_24650_ = 0i;
                            loop {
                                let _e4097 = phi_24651_;
                                let _e4099 = phi_24650_;
                                local_62 = _e4097;
                                if (_e4099 < _e3647) {
                                    let _e4103 = f32((1i << bitcast<u32>(_e4099)));
                                    let _e4108 = (1f - smoothstep((_e4103 * 15f), (_e4103 * 30f), _e167));
                                    if (_e4108 <= 0f) {
                                        phi_33620_ = _e4097;
                                        continue;
                                    }
                                    let _e4110 = vec2((0.5f * _e4103));
                                    let _e4113 = global.member_13;
                                    let _e4117 = ((_e3577 / _e4110) + fract((_e4113.xy / _e4110)));
                                    let _e4121 = vec3<f32>(_e4117.x, _e4117.y, f32(_e4099));
                                    let _e4127 = textureSampleLevel(global_16, global_15, vec2<f32>(_e4121.x, _e4121.y), i32(_e4121.z), 0f);
                                    phi_33620_ = (_e4097 + (_e4127.y * _e4108));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4132 = phi_33620_;
                                    phi_24651_ = _e4132;
                                    phi_24650_ = (_e4099 + 1i);
                                }
                            }
                            let _e4136 = local_62;
                            phi_24653_ = mix(_e4089, _e4136, _e4039.y);
                        }
                        let _e4139 = phi_24653_;
                        let _e4141 = ((_e3691 & 64u) != 0u);
                        phi_10699_ = _e4141;
                        if _e4141 {
                            phi_10699_ = (_e4039.z > 0.0001f);
                        }
                        let _e4145 = phi_10699_;
                        phi_24657_ = _e4139;
                        if _e4145 {
                            phi_24655_ = 0f;
                            phi_24654_ = 0i;
                            loop {
                                let _e4147 = phi_24655_;
                                let _e4149 = phi_24654_;
                                local_63 = _e4147;
                                if (_e4149 < _e3647) {
                                    let _e4153 = f32((1i << bitcast<u32>(_e4149)));
                                    let _e4158 = (1f - smoothstep((_e4153 * 15f), (_e4153 * 30f), _e167));
                                    if (_e4158 <= 0f) {
                                        phi_33621_ = _e4147;
                                        continue;
                                    }
                                    let _e4160 = vec2((0.5f * _e4153));
                                    let _e4163 = global.member_13;
                                    let _e4167 = ((_e3577 / _e4160) + fract((_e4163.xy / _e4160)));
                                    let _e4171 = vec3<f32>(_e4167.x, _e4167.y, f32(_e4149));
                                    let _e4177 = textureSampleLevel(global_18, global_17, vec2<f32>(_e4171.x, _e4171.y), i32(_e4171.z), 0f);
                                    phi_33621_ = (_e4147 + (_e4177.y * _e4158));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4182 = phi_33621_;
                                    phi_24655_ = _e4182;
                                    phi_24654_ = (_e4149 + 1i);
                                }
                            }
                            let _e4186 = local_63;
                            phi_24657_ = mix(_e4139, _e4186, _e4039.z);
                        }
                        let _e4189 = phi_24657_;
                        let _e4191 = ((_e3691 & 128u) != 0u);
                        phi_10717_ = _e4191;
                        if _e4191 {
                            phi_10717_ = (_e4039.w > 0.0001f);
                        }
                        let _e4195 = phi_10717_;
                        phi_24661_ = _e4189;
                        if _e4195 {
                            phi_24659_ = 0f;
                            phi_24658_ = 0i;
                            loop {
                                let _e4197 = phi_24659_;
                                let _e4199 = phi_24658_;
                                local_64 = _e4197;
                                if (_e4199 < _e3647) {
                                    let _e4203 = f32((1i << bitcast<u32>(_e4199)));
                                    let _e4208 = (1f - smoothstep((_e4203 * 15f), (_e4203 * 30f), _e167));
                                    if (_e4208 <= 0f) {
                                        phi_33622_ = _e4197;
                                        continue;
                                    }
                                    let _e4210 = vec2((0.5f * _e4203));
                                    let _e4213 = global.member_13;
                                    let _e4217 = ((_e3577 / _e4210) + fract((_e4213.xy / _e4210)));
                                    let _e4221 = vec3<f32>(_e4217.x, _e4217.y, f32(_e4199));
                                    let _e4227 = textureSampleLevel(global_20, global_19, vec2<f32>(_e4221.x, _e4221.y), i32(_e4221.z), 0f);
                                    phi_33622_ = (_e4197 + (_e4227.y * _e4208));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4232 = phi_33622_;
                                    phi_24659_ = _e4232;
                                    phi_24658_ = (_e4199 + 1i);
                                }
                            }
                            let _e4236 = local_64;
                            phi_24661_ = mix(_e4189, _e4236, _e4039.w);
                        }
                        let _e4239 = phi_24661_;
                        phi_24660_ = _e4239;
                    }
                    let _e4241 = phi_24660_;
                    let _e4244 = global.member_7[2u];
                    let _e4248 = global.member_7[3u];
                    phi_24841_ = (_e128 + clamp((_e4241 * _e4244), -(_e4248), _e4248));
                    break;
                }
            }
            let _e4253 = phi_24841_;
            let _e4254 = (_e3577 - vec2<f32>(0.35f, 0f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e4257 = local_65;
                    let _e7519 = local_132;
                    phi_12457_ = _e7519;
                    if _e4257 {
                        let _e4260 = global.member_7[1u];
                        phi_12457_ = (_e4260 < 0.5f);
                    }
                    let _e4263 = phi_12457_;
                    if _e4263 {
                        let _e4266 = global.member_11[0u];
                        phi_26387_ = _e128;
                        phi_26386_ = 0i;
                        loop {
                            let _e4270 = phi_26387_;
                            let _e4272 = phi_26386_;
                            local_135 = _e4270;
                            if (_e4272 < i32(min(_e4266, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e4274 = (_e4272 * 2i);
                                let _e4277 = global.member_12[_e4274];
                                let _e4281 = global.member_12[(_e4274 + 1i)];
                                let _e4282 = _e4277.xy;
                                let _e4288 = max(_e4277.w, 0.001f);
                                let _e4289 = (6.2831855f / _e4288);
                                let _e4298 = global.member_2[0u];
                                let _e4313 = global.member_14[(_e4272 / 4i)][(_e4272 - (i32(floor((f32(_e4272) / f32(4i)))) * 4i))];
                                phi_26387_ = (_e4270 + (_e4277.z * sin((((_e4289 * dot((_e4282 / vec2(max(length(_e4282), 0.0001f))), _e4254)) + (_e4298 * (_e4289 * (sqrt((1.56131f * _e4288)) * _e4281.y)))) + _e4313))));
                                phi_26386_ = (_e4272 + 1i);
                            }
                        }
                        let _e7592 = local_135;
                        phi_26388_ = _e7592;
                        break;
                    }
                    let _e4322 = global.member_7[1u];
                    let _e4324 = i32(min(_e4322, 16f));
                    phi_24843_ = 0f;
                    phi_24842_ = 0i;
                    loop {
                        let _e4326 = phi_24843_;
                        let _e4328 = phi_24842_;
                        local_66 = _e4326;
                        local_133 = _e4326;
                        local_134 = _e4326;
                        if (_e4328 < _e4324) {
                            let _e4332 = f32((1i << bitcast<u32>(_e4328)));
                            let _e4337 = (1f - smoothstep((_e4332 * 15f), (_e4332 * 30f), _e167));
                            if (_e4337 <= 0f) {
                                phi_33623_ = _e4326;
                                continue;
                            }
                            let _e4339 = vec2((0.5f * _e4332));
                            let _e4342 = global.member_13;
                            let _e4346 = ((_e4254 / _e4339) + fract((_e4342.xy / _e4339)));
                            let _e4350 = vec3<f32>(_e4346.x, _e4346.y, f32(_e4328));
                            let _e4356 = textureSampleLevel(global_22, global_21, vec2<f32>(_e4350.x, _e4350.y), i32(_e4350.z), 0f);
                            phi_33623_ = (_e4326 + (_e4356.y * _e4337));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e4361 = phi_33623_;
                            phi_24843_ = _e4361;
                            phi_24842_ = (_e4328 + 1i);
                        }
                    }
                    let _e4365 = global.member_8[0u];
                    let _e4368 = u32((max(_e4365, 0f) + 0.5f));
                    let _e7589 = local_134;
                    phi_26207_ = _e7589;
                    if (_e4368 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e4371 = (_e4368 == 0u);
                                local_71 = _e4371;
                                if _e4371 {
                                    phi_24851_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e4374 = global.member_10[0u];
                                let _e4377 = min(i32((_e4374 + 0.5f)), 7i);
                                if (_e4377 <= 0i) {
                                    phi_24851_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e4379 = textureDimensions(global_2, 0i);
                                let _e4382 = f32(vec2<i32>(_e4379).x);
                                phi_24844_ = 0i;
                                loop {
                                    let _e4384 = phi_24844_;
                                    phi_24852_ = vec4<f32>();
                                    phi_24847_ = false;
                                    if (_e4384 < 7i) {
                                        if (_e4384 >= _e4377) {
                                            phi_24852_ = vec4<f32>();
                                            phi_24847_ = false;
                                            break;
                                        }
                                        let _e4389 = global.member_9[_e4384];
                                        let _e4395 = ((_e4254 - _e4389.xy) / vec2((_e4389.z * _e4382)));
                                        let _e4397 = all((_e4395 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_12865_ = _e4397;
                                        if _e4397 {
                                            phi_12865_ = all((_e4395 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e4401 = phi_12865_;
                                        if _e4401 {
                                            let _e4405 = vec3<f32>(_e4395.x, _e4395.y, f32(_e4384));
                                            let _e4411 = textureSampleLevel(global_2, global_1, vec2<f32>(_e4405.x, _e4405.y), i32(_e4405.z), 0f);
                                            phi_24852_ = clamp(_e4411, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_24847_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_24844_ = (_e4384 + 1i);
                                    }
                                }
                                let _e4415 = phi_24852_;
                                let _e4417 = phi_24847_;
                                phi_24851_ = _e4415;
                                if _e4417 {
                                    break;
                                }
                                let _e4418 = (_e4377 - 1i);
                                let _e4421 = global.member_9[_e4418];
                                let _e4428 = clamp(((_e4254 - _e4421.xy) / vec2((_e4421.z * _e4382))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e4432 = vec3<f32>(_e4428.x, _e4428.y, f32(_e4418));
                                let _e4438 = textureSampleLevel(global_2, global_1, vec2<f32>(_e4432.x, _e4432.y), i32(_e4432.z), 0f);
                                phi_24851_ = clamp(_e4438, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e4441 = phi_24851_;
                        let _e4443 = ((_e4368 & 1u) != 0u);
                        phi_12479_ = _e4443;
                        if _e4443 {
                            phi_12479_ = (_e4441.x > 0.0001f);
                        }
                        let _e4447 = phi_12479_;
                        let _e7538 = local_133;
                        phi_25505_ = _e7538;
                        if _e4447 {
                            phi_25503_ = 0f;
                            phi_25502_ = 0i;
                            loop {
                                let _e4449 = phi_25503_;
                                let _e4451 = phi_25502_;
                                local_67 = _e4449;
                                if (_e4451 < _e4324) {
                                    let _e4455 = f32((1i << bitcast<u32>(_e4451)));
                                    let _e4460 = (1f - smoothstep((_e4455 * 15f), (_e4455 * 30f), _e167));
                                    if (_e4460 <= 0f) {
                                        phi_33625_ = _e4449;
                                        continue;
                                    }
                                    let _e4462 = vec2((0.5f * _e4455));
                                    let _e4465 = global.member_13;
                                    let _e4469 = ((_e4254 / _e4462) + fract((_e4465.xy / _e4462)));
                                    let _e4473 = vec3<f32>(_e4469.x, _e4469.y, f32(_e4451));
                                    let _e4479 = textureSampleLevel(global_6, global_5, vec2<f32>(_e4473.x, _e4473.y), i32(_e4473.z), 0f);
                                    phi_33625_ = (_e4449 + (_e4479.y * _e4460));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4484 = phi_33625_;
                                    phi_25503_ = _e4484;
                                    phi_25502_ = (_e4451 + 1i);
                                }
                            }
                            let _e4488 = local_66;
                            let _e4490 = local_67;
                            phi_25505_ = mix(_e4488, _e4490, _e4441.x);
                        }
                        let _e4493 = phi_25505_;
                        let _e4495 = ((_e4368 & 2u) != 0u);
                        phi_12497_ = _e4495;
                        if _e4495 {
                            phi_12497_ = (_e4441.y > 0.0001f);
                        }
                        let _e4499 = phi_12497_;
                        phi_25509_ = _e4493;
                        if _e4499 {
                            phi_25507_ = 0f;
                            phi_25506_ = 0i;
                            loop {
                                let _e4501 = phi_25507_;
                                let _e4503 = phi_25506_;
                                local_68 = _e4501;
                                if (_e4503 < _e4324) {
                                    let _e4507 = f32((1i << bitcast<u32>(_e4503)));
                                    let _e4512 = (1f - smoothstep((_e4507 * 15f), (_e4507 * 30f), _e167));
                                    if (_e4512 <= 0f) {
                                        phi_33626_ = _e4501;
                                        continue;
                                    }
                                    let _e4514 = vec2((0.5f * _e4507));
                                    let _e4517 = global.member_13;
                                    let _e4521 = ((_e4254 / _e4514) + fract((_e4517.xy / _e4514)));
                                    let _e4525 = vec3<f32>(_e4521.x, _e4521.y, f32(_e4503));
                                    let _e4531 = textureSampleLevel(global_8, global_7, vec2<f32>(_e4525.x, _e4525.y), i32(_e4525.z), 0f);
                                    phi_33626_ = (_e4501 + (_e4531.y * _e4512));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4536 = phi_33626_;
                                    phi_25507_ = _e4536;
                                    phi_25506_ = (_e4503 + 1i);
                                }
                            }
                            let _e4540 = local_68;
                            phi_25509_ = mix(_e4493, _e4540, _e4441.y);
                        }
                        let _e4543 = phi_25509_;
                        let _e4545 = ((_e4368 & 4u) != 0u);
                        phi_12515_ = _e4545;
                        if _e4545 {
                            phi_12515_ = (_e4441.z > 0.0001f);
                        }
                        let _e4549 = phi_12515_;
                        phi_25513_ = _e4543;
                        if _e4549 {
                            phi_25511_ = 0f;
                            phi_25510_ = 0i;
                            loop {
                                let _e4551 = phi_25511_;
                                let _e4553 = phi_25510_;
                                local_69 = _e4551;
                                if (_e4553 < _e4324) {
                                    let _e4557 = f32((1i << bitcast<u32>(_e4553)));
                                    let _e4562 = (1f - smoothstep((_e4557 * 15f), (_e4557 * 30f), _e167));
                                    if (_e4562 <= 0f) {
                                        phi_33627_ = _e4551;
                                        continue;
                                    }
                                    let _e4564 = vec2((0.5f * _e4557));
                                    let _e4567 = global.member_13;
                                    let _e4571 = ((_e4254 / _e4564) + fract((_e4567.xy / _e4564)));
                                    let _e4575 = vec3<f32>(_e4571.x, _e4571.y, f32(_e4553));
                                    let _e4581 = textureSampleLevel(global_10, global_9, vec2<f32>(_e4575.x, _e4575.y), i32(_e4575.z), 0f);
                                    phi_33627_ = (_e4551 + (_e4581.y * _e4562));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4586 = phi_33627_;
                                    phi_25511_ = _e4586;
                                    phi_25510_ = (_e4553 + 1i);
                                }
                            }
                            let _e4590 = local_69;
                            phi_25513_ = mix(_e4543, _e4590, _e4441.z);
                        }
                        let _e4593 = phi_25513_;
                        let _e4595 = ((_e4368 & 8u) != 0u);
                        phi_12533_ = _e4595;
                        if _e4595 {
                            phi_12533_ = (_e4441.w > 0.0001f);
                        }
                        let _e4599 = phi_12533_;
                        phi_26187_ = _e4593;
                        if _e4599 {
                            phi_25515_ = 0f;
                            phi_25514_ = 0i;
                            loop {
                                let _e4601 = phi_25515_;
                                let _e4603 = phi_25514_;
                                local_70 = _e4601;
                                if (_e4603 < _e4324) {
                                    let _e4607 = f32((1i << bitcast<u32>(_e4603)));
                                    let _e4612 = (1f - smoothstep((_e4607 * 15f), (_e4607 * 30f), _e167));
                                    if (_e4612 <= 0f) {
                                        phi_33628_ = _e4601;
                                        continue;
                                    }
                                    let _e4614 = vec2((0.5f * _e4607));
                                    let _e4617 = global.member_13;
                                    let _e4621 = ((_e4254 / _e4614) + fract((_e4617.xy / _e4614)));
                                    let _e4625 = vec3<f32>(_e4621.x, _e4621.y, f32(_e4603));
                                    let _e4631 = textureSampleLevel(global_12, global_11, vec2<f32>(_e4625.x, _e4625.y), i32(_e4625.z), 0f);
                                    phi_33628_ = (_e4601 + (_e4631.y * _e4612));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4636 = phi_33628_;
                                    phi_25515_ = _e4636;
                                    phi_25514_ = (_e4603 + 1i);
                                }
                            }
                            let _e4640 = local_70;
                            phi_26187_ = mix(_e4593, _e4640, _e4441.w);
                        }
                        let _e4643 = phi_26187_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e4646 = local_71;
                                if _e4646 {
                                    phi_25523_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e4649 = global.member_10[0u];
                                let _e4652 = min(i32((_e4649 + 0.5f)), 7i);
                                if (_e4652 <= 0i) {
                                    phi_25523_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e4654 = textureDimensions(global_2, 0i);
                                let _e4657 = f32(vec2<i32>(_e4654).x);
                                phi_25516_ = 0i;
                                loop {
                                    let _e4659 = phi_25516_;
                                    phi_25524_ = vec4<f32>();
                                    phi_25519_ = false;
                                    if (_e4659 < 7i) {
                                        if (_e4659 >= _e4652) {
                                            phi_25524_ = vec4<f32>();
                                            phi_25519_ = false;
                                            break;
                                        }
                                        let _e4664 = global.member_9[_e4659];
                                        let _e4670 = ((_e4254 - _e4664.xy) / vec2((_e4664.z * _e4657)));
                                        let _e4672 = all((_e4670 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_13592_ = _e4672;
                                        if _e4672 {
                                            phi_13592_ = all((_e4670 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e4676 = phi_13592_;
                                        if _e4676 {
                                            let _e4680 = vec3<f32>(_e4670.x, _e4670.y, f32(_e4659));
                                            let _e4686 = textureSampleLevel(global_4, global_3, vec2<f32>(_e4680.x, _e4680.y), i32(_e4680.z), 0f);
                                            phi_25524_ = clamp(_e4686, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_25519_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_25516_ = (_e4659 + 1i);
                                    }
                                }
                                let _e4690 = phi_25524_;
                                let _e4692 = phi_25519_;
                                phi_25523_ = _e4690;
                                if _e4692 {
                                    break;
                                }
                                let _e4693 = (_e4652 - 1i);
                                let _e4696 = global.member_9[_e4693];
                                let _e4703 = clamp(((_e4254 - _e4696.xy) / vec2((_e4696.z * _e4657))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e4707 = vec3<f32>(_e4703.x, _e4703.y, f32(_e4693));
                                let _e4713 = textureSampleLevel(global_4, global_3, vec2<f32>(_e4707.x, _e4707.y), i32(_e4707.z), 0f);
                                phi_25523_ = clamp(_e4713, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e4716 = phi_25523_;
                        let _e4718 = ((_e4368 & 16u) != 0u);
                        phi_12553_ = _e4718;
                        if _e4718 {
                            phi_12553_ = (_e4716.x > 0.0001f);
                        }
                        let _e4722 = phi_12553_;
                        phi_26196_ = _e4643;
                        if _e4722 {
                            phi_26194_ = 0f;
                            phi_26193_ = 0i;
                            loop {
                                let _e4724 = phi_26194_;
                                let _e4726 = phi_26193_;
                                local_72 = _e4724;
                                if (_e4726 < _e4324) {
                                    let _e4730 = f32((1i << bitcast<u32>(_e4726)));
                                    let _e4735 = (1f - smoothstep((_e4730 * 15f), (_e4730 * 30f), _e167));
                                    if (_e4735 <= 0f) {
                                        phi_33662_ = _e4724;
                                        continue;
                                    }
                                    let _e4737 = vec2((0.5f * _e4730));
                                    let _e4740 = global.member_13;
                                    let _e4744 = ((_e4254 / _e4737) + fract((_e4740.xy / _e4737)));
                                    let _e4748 = vec3<f32>(_e4744.x, _e4744.y, f32(_e4726));
                                    let _e4754 = textureSampleLevel(global_14, global_13, vec2<f32>(_e4748.x, _e4748.y), i32(_e4748.z), 0f);
                                    phi_33662_ = (_e4724 + (_e4754.y * _e4735));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4759 = phi_33662_;
                                    phi_26194_ = _e4759;
                                    phi_26193_ = (_e4726 + 1i);
                                }
                            }
                            let _e4763 = local_72;
                            phi_26196_ = mix(_e4643, _e4763, _e4716.x);
                        }
                        let _e4766 = phi_26196_;
                        let _e4768 = ((_e4368 & 32u) != 0u);
                        phi_12571_ = _e4768;
                        if _e4768 {
                            phi_12571_ = (_e4716.y > 0.0001f);
                        }
                        let _e4772 = phi_12571_;
                        phi_26200_ = _e4766;
                        if _e4772 {
                            phi_26198_ = 0f;
                            phi_26197_ = 0i;
                            loop {
                                let _e4774 = phi_26198_;
                                let _e4776 = phi_26197_;
                                local_73 = _e4774;
                                if (_e4776 < _e4324) {
                                    let _e4780 = f32((1i << bitcast<u32>(_e4776)));
                                    let _e4785 = (1f - smoothstep((_e4780 * 15f), (_e4780 * 30f), _e167));
                                    if (_e4785 <= 0f) {
                                        phi_33663_ = _e4774;
                                        continue;
                                    }
                                    let _e4787 = vec2((0.5f * _e4780));
                                    let _e4790 = global.member_13;
                                    let _e4794 = ((_e4254 / _e4787) + fract((_e4790.xy / _e4787)));
                                    let _e4798 = vec3<f32>(_e4794.x, _e4794.y, f32(_e4776));
                                    let _e4804 = textureSampleLevel(global_16, global_15, vec2<f32>(_e4798.x, _e4798.y), i32(_e4798.z), 0f);
                                    phi_33663_ = (_e4774 + (_e4804.y * _e4785));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4809 = phi_33663_;
                                    phi_26198_ = _e4809;
                                    phi_26197_ = (_e4776 + 1i);
                                }
                            }
                            let _e4813 = local_73;
                            phi_26200_ = mix(_e4766, _e4813, _e4716.y);
                        }
                        let _e4816 = phi_26200_;
                        let _e4818 = ((_e4368 & 64u) != 0u);
                        phi_12589_ = _e4818;
                        if _e4818 {
                            phi_12589_ = (_e4716.z > 0.0001f);
                        }
                        let _e4822 = phi_12589_;
                        phi_26204_ = _e4816;
                        if _e4822 {
                            phi_26202_ = 0f;
                            phi_26201_ = 0i;
                            loop {
                                let _e4824 = phi_26202_;
                                let _e4826 = phi_26201_;
                                local_74 = _e4824;
                                if (_e4826 < _e4324) {
                                    let _e4830 = f32((1i << bitcast<u32>(_e4826)));
                                    let _e4835 = (1f - smoothstep((_e4830 * 15f), (_e4830 * 30f), _e167));
                                    if (_e4835 <= 0f) {
                                        phi_33664_ = _e4824;
                                        continue;
                                    }
                                    let _e4837 = vec2((0.5f * _e4830));
                                    let _e4840 = global.member_13;
                                    let _e4844 = ((_e4254 / _e4837) + fract((_e4840.xy / _e4837)));
                                    let _e4848 = vec3<f32>(_e4844.x, _e4844.y, f32(_e4826));
                                    let _e4854 = textureSampleLevel(global_18, global_17, vec2<f32>(_e4848.x, _e4848.y), i32(_e4848.z), 0f);
                                    phi_33664_ = (_e4824 + (_e4854.y * _e4835));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4859 = phi_33664_;
                                    phi_26202_ = _e4859;
                                    phi_26201_ = (_e4826 + 1i);
                                }
                            }
                            let _e4863 = local_74;
                            phi_26204_ = mix(_e4816, _e4863, _e4716.z);
                        }
                        let _e4866 = phi_26204_;
                        let _e4868 = ((_e4368 & 128u) != 0u);
                        phi_12607_ = _e4868;
                        if _e4868 {
                            phi_12607_ = (_e4716.w > 0.0001f);
                        }
                        let _e4872 = phi_12607_;
                        phi_26208_ = _e4866;
                        if _e4872 {
                            phi_26206_ = 0f;
                            phi_26205_ = 0i;
                            loop {
                                let _e4874 = phi_26206_;
                                let _e4876 = phi_26205_;
                                local_75 = _e4874;
                                if (_e4876 < _e4324) {
                                    let _e4880 = f32((1i << bitcast<u32>(_e4876)));
                                    let _e4885 = (1f - smoothstep((_e4880 * 15f), (_e4880 * 30f), _e167));
                                    if (_e4885 <= 0f) {
                                        phi_33665_ = _e4874;
                                        continue;
                                    }
                                    let _e4887 = vec2((0.5f * _e4880));
                                    let _e4890 = global.member_13;
                                    let _e4894 = ((_e4254 / _e4887) + fract((_e4890.xy / _e4887)));
                                    let _e4898 = vec3<f32>(_e4894.x, _e4894.y, f32(_e4876));
                                    let _e4904 = textureSampleLevel(global_20, global_19, vec2<f32>(_e4898.x, _e4898.y), i32(_e4898.z), 0f);
                                    phi_33665_ = (_e4874 + (_e4904.y * _e4885));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e4909 = phi_33665_;
                                    phi_26206_ = _e4909;
                                    phi_26205_ = (_e4876 + 1i);
                                }
                            }
                            let _e4913 = local_75;
                            phi_26208_ = mix(_e4866, _e4913, _e4716.w);
                        }
                        let _e4916 = phi_26208_;
                        phi_26207_ = _e4916;
                    }
                    let _e4918 = phi_26207_;
                    let _e4921 = global.member_7[2u];
                    let _e4925 = global.member_7[3u];
                    phi_26388_ = (_e128 + clamp((_e4918 * _e4921), -(_e4925), _e4925));
                    break;
                }
            }
            let _e4930 = phi_26388_;
            let _e4931 = (_e3577 + vec2<f32>(0.35f, 0f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e4934 = local_76;
                    let _e7596 = local_136;
                    phi_14298_ = _e7596;
                    if _e4934 {
                        let _e4937 = global.member_7[1u];
                        phi_14298_ = (_e4937 < 0.5f);
                    }
                    let _e4940 = phi_14298_;
                    if _e4940 {
                        let _e4943 = global.member_11[0u];
                        phi_28146_ = _e128;
                        phi_28145_ = 0i;
                        loop {
                            let _e4947 = phi_28146_;
                            let _e4949 = phi_28145_;
                            local_139 = _e4947;
                            if (_e4949 < i32(min(_e4943, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e4951 = (_e4949 * 2i);
                                let _e4954 = global.member_12[_e4951];
                                let _e4958 = global.member_12[(_e4951 + 1i)];
                                let _e4959 = _e4954.xy;
                                let _e4965 = max(_e4954.w, 0.001f);
                                let _e4966 = (6.2831855f / _e4965);
                                let _e4975 = global.member_2[0u];
                                let _e4990 = global.member_14[(_e4949 / 4i)][(_e4949 - (i32(floor((f32(_e4949) / f32(4i)))) * 4i))];
                                phi_28146_ = (_e4947 + (_e4954.z * sin((((_e4966 * dot((_e4959 / vec2(max(length(_e4959), 0.0001f))), _e4931)) + (_e4975 * (_e4966 * (sqrt((1.56131f * _e4965)) * _e4958.y)))) + _e4990))));
                                phi_28145_ = (_e4949 + 1i);
                            }
                        }
                        let _e7669 = local_139;
                        phi_28147_ = _e7669;
                        break;
                    }
                    let _e4999 = global.member_7[1u];
                    let _e5001 = i32(min(_e4999, 16f));
                    phi_26390_ = 0f;
                    phi_26389_ = 0i;
                    loop {
                        let _e5003 = phi_26390_;
                        let _e5005 = phi_26389_;
                        local_77 = _e5003;
                        local_137 = _e5003;
                        local_138 = _e5003;
                        if (_e5005 < _e5001) {
                            let _e5009 = f32((1i << bitcast<u32>(_e5005)));
                            let _e5014 = (1f - smoothstep((_e5009 * 15f), (_e5009 * 30f), _e167));
                            if (_e5014 <= 0f) {
                                phi_33666_ = _e5003;
                                continue;
                            }
                            let _e5016 = vec2((0.5f * _e5009));
                            let _e5019 = global.member_13;
                            let _e5023 = ((_e4931 / _e5016) + fract((_e5019.xy / _e5016)));
                            let _e5027 = vec3<f32>(_e5023.x, _e5023.y, f32(_e5005));
                            let _e5033 = textureSampleLevel(global_22, global_21, vec2<f32>(_e5027.x, _e5027.y), i32(_e5027.z), 0f);
                            phi_33666_ = (_e5003 + (_e5033.y * _e5014));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e5038 = phi_33666_;
                            phi_26390_ = _e5038;
                            phi_26389_ = (_e5005 + 1i);
                        }
                    }
                    let _e5042 = global.member_8[0u];
                    let _e5045 = u32((max(_e5042, 0f) + 0.5f));
                    let _e7666 = local_138;
                    phi_27966_ = _e7666;
                    if (_e5045 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e5048 = (_e5045 == 0u);
                                local_82 = _e5048;
                                if _e5048 {
                                    phi_26398_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5051 = global.member_10[0u];
                                let _e5054 = min(i32((_e5051 + 0.5f)), 7i);
                                if (_e5054 <= 0i) {
                                    phi_26398_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5056 = textureDimensions(global_2, 0i);
                                let _e5059 = f32(vec2<i32>(_e5056).x);
                                phi_26391_ = 0i;
                                loop {
                                    let _e5061 = phi_26391_;
                                    phi_26399_ = vec4<f32>();
                                    phi_26394_ = false;
                                    if (_e5061 < 7i) {
                                        if (_e5061 >= _e5054) {
                                            phi_26399_ = vec4<f32>();
                                            phi_26394_ = false;
                                            break;
                                        }
                                        let _e5066 = global.member_9[_e5061];
                                        let _e5072 = ((_e4931 - _e5066.xy) / vec2((_e5066.z * _e5059)));
                                        let _e5074 = all((_e5072 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_14706_ = _e5074;
                                        if _e5074 {
                                            phi_14706_ = all((_e5072 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e5078 = phi_14706_;
                                        if _e5078 {
                                            let _e5082 = vec3<f32>(_e5072.x, _e5072.y, f32(_e5061));
                                            let _e5088 = textureSampleLevel(global_2, global_1, vec2<f32>(_e5082.x, _e5082.y), i32(_e5082.z), 0f);
                                            phi_26399_ = clamp(_e5088, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_26394_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_26391_ = (_e5061 + 1i);
                                    }
                                }
                                let _e5092 = phi_26399_;
                                let _e5094 = phi_26394_;
                                phi_26398_ = _e5092;
                                if _e5094 {
                                    break;
                                }
                                let _e5095 = (_e5054 - 1i);
                                let _e5098 = global.member_9[_e5095];
                                let _e5105 = clamp(((_e4931 - _e5098.xy) / vec2((_e5098.z * _e5059))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e5109 = vec3<f32>(_e5105.x, _e5105.y, f32(_e5095));
                                let _e5115 = textureSampleLevel(global_2, global_1, vec2<f32>(_e5109.x, _e5109.y), i32(_e5109.z), 0f);
                                phi_26398_ = clamp(_e5115, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e5118 = phi_26398_;
                        let _e5120 = ((_e5045 & 1u) != 0u);
                        phi_14320_ = _e5120;
                        if _e5120 {
                            phi_14320_ = (_e5118.x > 0.0001f);
                        }
                        let _e5124 = phi_14320_;
                        let _e7615 = local_137;
                        phi_27158_ = _e7615;
                        if _e5124 {
                            phi_27156_ = 0f;
                            phi_27155_ = 0i;
                            loop {
                                let _e5126 = phi_27156_;
                                let _e5128 = phi_27155_;
                                local_78 = _e5126;
                                if (_e5128 < _e5001) {
                                    let _e5132 = f32((1i << bitcast<u32>(_e5128)));
                                    let _e5137 = (1f - smoothstep((_e5132 * 15f), (_e5132 * 30f), _e167));
                                    if (_e5137 <= 0f) {
                                        phi_33668_ = _e5126;
                                        continue;
                                    }
                                    let _e5139 = vec2((0.5f * _e5132));
                                    let _e5142 = global.member_13;
                                    let _e5146 = ((_e4931 / _e5139) + fract((_e5142.xy / _e5139)));
                                    let _e5150 = vec3<f32>(_e5146.x, _e5146.y, f32(_e5128));
                                    let _e5156 = textureSampleLevel(global_6, global_5, vec2<f32>(_e5150.x, _e5150.y), i32(_e5150.z), 0f);
                                    phi_33668_ = (_e5126 + (_e5156.y * _e5137));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5161 = phi_33668_;
                                    phi_27156_ = _e5161;
                                    phi_27155_ = (_e5128 + 1i);
                                }
                            }
                            let _e5165 = local_77;
                            let _e5167 = local_78;
                            phi_27158_ = mix(_e5165, _e5167, _e5118.x);
                        }
                        let _e5170 = phi_27158_;
                        let _e5172 = ((_e5045 & 2u) != 0u);
                        phi_14338_ = _e5172;
                        if _e5172 {
                            phi_14338_ = (_e5118.y > 0.0001f);
                        }
                        let _e5176 = phi_14338_;
                        phi_27162_ = _e5170;
                        if _e5176 {
                            phi_27160_ = 0f;
                            phi_27159_ = 0i;
                            loop {
                                let _e5178 = phi_27160_;
                                let _e5180 = phi_27159_;
                                local_79 = _e5178;
                                if (_e5180 < _e5001) {
                                    let _e5184 = f32((1i << bitcast<u32>(_e5180)));
                                    let _e5189 = (1f - smoothstep((_e5184 * 15f), (_e5184 * 30f), _e167));
                                    if (_e5189 <= 0f) {
                                        phi_33669_ = _e5178;
                                        continue;
                                    }
                                    let _e5191 = vec2((0.5f * _e5184));
                                    let _e5194 = global.member_13;
                                    let _e5198 = ((_e4931 / _e5191) + fract((_e5194.xy / _e5191)));
                                    let _e5202 = vec3<f32>(_e5198.x, _e5198.y, f32(_e5180));
                                    let _e5208 = textureSampleLevel(global_8, global_7, vec2<f32>(_e5202.x, _e5202.y), i32(_e5202.z), 0f);
                                    phi_33669_ = (_e5178 + (_e5208.y * _e5189));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5213 = phi_33669_;
                                    phi_27160_ = _e5213;
                                    phi_27159_ = (_e5180 + 1i);
                                }
                            }
                            let _e5217 = local_79;
                            phi_27162_ = mix(_e5170, _e5217, _e5118.y);
                        }
                        let _e5220 = phi_27162_;
                        let _e5222 = ((_e5045 & 4u) != 0u);
                        phi_14356_ = _e5222;
                        if _e5222 {
                            phi_14356_ = (_e5118.z > 0.0001f);
                        }
                        let _e5226 = phi_14356_;
                        phi_27166_ = _e5220;
                        if _e5226 {
                            phi_27164_ = 0f;
                            phi_27163_ = 0i;
                            loop {
                                let _e5228 = phi_27164_;
                                let _e5230 = phi_27163_;
                                local_80 = _e5228;
                                if (_e5230 < _e5001) {
                                    let _e5234 = f32((1i << bitcast<u32>(_e5230)));
                                    let _e5239 = (1f - smoothstep((_e5234 * 15f), (_e5234 * 30f), _e167));
                                    if (_e5239 <= 0f) {
                                        phi_33670_ = _e5228;
                                        continue;
                                    }
                                    let _e5241 = vec2((0.5f * _e5234));
                                    let _e5244 = global.member_13;
                                    let _e5248 = ((_e4931 / _e5241) + fract((_e5244.xy / _e5241)));
                                    let _e5252 = vec3<f32>(_e5248.x, _e5248.y, f32(_e5230));
                                    let _e5258 = textureSampleLevel(global_10, global_9, vec2<f32>(_e5252.x, _e5252.y), i32(_e5252.z), 0f);
                                    phi_33670_ = (_e5228 + (_e5258.y * _e5239));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5263 = phi_33670_;
                                    phi_27164_ = _e5263;
                                    phi_27163_ = (_e5230 + 1i);
                                }
                            }
                            let _e5267 = local_80;
                            phi_27166_ = mix(_e5220, _e5267, _e5118.z);
                        }
                        let _e5270 = phi_27166_;
                        let _e5272 = ((_e5045 & 8u) != 0u);
                        phi_14374_ = _e5272;
                        if _e5272 {
                            phi_14374_ = (_e5118.w > 0.0001f);
                        }
                        let _e5276 = phi_14374_;
                        phi_27946_ = _e5270;
                        if _e5276 {
                            phi_27168_ = 0f;
                            phi_27167_ = 0i;
                            loop {
                                let _e5278 = phi_27168_;
                                let _e5280 = phi_27167_;
                                local_81 = _e5278;
                                if (_e5280 < _e5001) {
                                    let _e5284 = f32((1i << bitcast<u32>(_e5280)));
                                    let _e5289 = (1f - smoothstep((_e5284 * 15f), (_e5284 * 30f), _e167));
                                    if (_e5289 <= 0f) {
                                        phi_33671_ = _e5278;
                                        continue;
                                    }
                                    let _e5291 = vec2((0.5f * _e5284));
                                    let _e5294 = global.member_13;
                                    let _e5298 = ((_e4931 / _e5291) + fract((_e5294.xy / _e5291)));
                                    let _e5302 = vec3<f32>(_e5298.x, _e5298.y, f32(_e5280));
                                    let _e5308 = textureSampleLevel(global_12, global_11, vec2<f32>(_e5302.x, _e5302.y), i32(_e5302.z), 0f);
                                    phi_33671_ = (_e5278 + (_e5308.y * _e5289));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5313 = phi_33671_;
                                    phi_27168_ = _e5313;
                                    phi_27167_ = (_e5280 + 1i);
                                }
                            }
                            let _e5317 = local_81;
                            phi_27946_ = mix(_e5270, _e5317, _e5118.w);
                        }
                        let _e5320 = phi_27946_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e5323 = local_82;
                                if _e5323 {
                                    phi_27176_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5326 = global.member_10[0u];
                                let _e5329 = min(i32((_e5326 + 0.5f)), 7i);
                                if (_e5329 <= 0i) {
                                    phi_27176_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5331 = textureDimensions(global_2, 0i);
                                let _e5334 = f32(vec2<i32>(_e5331).x);
                                phi_27169_ = 0i;
                                loop {
                                    let _e5336 = phi_27169_;
                                    phi_27177_ = vec4<f32>();
                                    phi_27172_ = false;
                                    if (_e5336 < 7i) {
                                        if (_e5336 >= _e5329) {
                                            phi_27177_ = vec4<f32>();
                                            phi_27172_ = false;
                                            break;
                                        }
                                        let _e5341 = global.member_9[_e5336];
                                        let _e5347 = ((_e4931 - _e5341.xy) / vec2((_e5341.z * _e5334)));
                                        let _e5349 = all((_e5347 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_15433_ = _e5349;
                                        if _e5349 {
                                            phi_15433_ = all((_e5347 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e5353 = phi_15433_;
                                        if _e5353 {
                                            let _e5357 = vec3<f32>(_e5347.x, _e5347.y, f32(_e5336));
                                            let _e5363 = textureSampleLevel(global_4, global_3, vec2<f32>(_e5357.x, _e5357.y), i32(_e5357.z), 0f);
                                            phi_27177_ = clamp(_e5363, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_27172_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_27169_ = (_e5336 + 1i);
                                    }
                                }
                                let _e5367 = phi_27177_;
                                let _e5369 = phi_27172_;
                                phi_27176_ = _e5367;
                                if _e5369 {
                                    break;
                                }
                                let _e5370 = (_e5329 - 1i);
                                let _e5373 = global.member_9[_e5370];
                                let _e5380 = clamp(((_e4931 - _e5373.xy) / vec2((_e5373.z * _e5334))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e5384 = vec3<f32>(_e5380.x, _e5380.y, f32(_e5370));
                                let _e5390 = textureSampleLevel(global_4, global_3, vec2<f32>(_e5384.x, _e5384.y), i32(_e5384.z), 0f);
                                phi_27176_ = clamp(_e5390, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e5393 = phi_27176_;
                        let _e5395 = ((_e5045 & 16u) != 0u);
                        phi_14394_ = _e5395;
                        if _e5395 {
                            phi_14394_ = (_e5393.x > 0.0001f);
                        }
                        let _e5399 = phi_14394_;
                        phi_27955_ = _e5320;
                        if _e5399 {
                            phi_27953_ = 0f;
                            phi_27952_ = 0i;
                            loop {
                                let _e5401 = phi_27953_;
                                let _e5403 = phi_27952_;
                                local_83 = _e5401;
                                if (_e5403 < _e5001) {
                                    let _e5407 = f32((1i << bitcast<u32>(_e5403)));
                                    let _e5412 = (1f - smoothstep((_e5407 * 15f), (_e5407 * 30f), _e167));
                                    if (_e5412 <= 0f) {
                                        phi_33705_ = _e5401;
                                        continue;
                                    }
                                    let _e5414 = vec2((0.5f * _e5407));
                                    let _e5417 = global.member_13;
                                    let _e5421 = ((_e4931 / _e5414) + fract((_e5417.xy / _e5414)));
                                    let _e5425 = vec3<f32>(_e5421.x, _e5421.y, f32(_e5403));
                                    let _e5431 = textureSampleLevel(global_14, global_13, vec2<f32>(_e5425.x, _e5425.y), i32(_e5425.z), 0f);
                                    phi_33705_ = (_e5401 + (_e5431.y * _e5412));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5436 = phi_33705_;
                                    phi_27953_ = _e5436;
                                    phi_27952_ = (_e5403 + 1i);
                                }
                            }
                            let _e5440 = local_83;
                            phi_27955_ = mix(_e5320, _e5440, _e5393.x);
                        }
                        let _e5443 = phi_27955_;
                        let _e5445 = ((_e5045 & 32u) != 0u);
                        phi_14412_ = _e5445;
                        if _e5445 {
                            phi_14412_ = (_e5393.y > 0.0001f);
                        }
                        let _e5449 = phi_14412_;
                        phi_27959_ = _e5443;
                        if _e5449 {
                            phi_27957_ = 0f;
                            phi_27956_ = 0i;
                            loop {
                                let _e5451 = phi_27957_;
                                let _e5453 = phi_27956_;
                                local_84 = _e5451;
                                if (_e5453 < _e5001) {
                                    let _e5457 = f32((1i << bitcast<u32>(_e5453)));
                                    let _e5462 = (1f - smoothstep((_e5457 * 15f), (_e5457 * 30f), _e167));
                                    if (_e5462 <= 0f) {
                                        phi_33706_ = _e5451;
                                        continue;
                                    }
                                    let _e5464 = vec2((0.5f * _e5457));
                                    let _e5467 = global.member_13;
                                    let _e5471 = ((_e4931 / _e5464) + fract((_e5467.xy / _e5464)));
                                    let _e5475 = vec3<f32>(_e5471.x, _e5471.y, f32(_e5453));
                                    let _e5481 = textureSampleLevel(global_16, global_15, vec2<f32>(_e5475.x, _e5475.y), i32(_e5475.z), 0f);
                                    phi_33706_ = (_e5451 + (_e5481.y * _e5462));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5486 = phi_33706_;
                                    phi_27957_ = _e5486;
                                    phi_27956_ = (_e5453 + 1i);
                                }
                            }
                            let _e5490 = local_84;
                            phi_27959_ = mix(_e5443, _e5490, _e5393.y);
                        }
                        let _e5493 = phi_27959_;
                        let _e5495 = ((_e5045 & 64u) != 0u);
                        phi_14430_ = _e5495;
                        if _e5495 {
                            phi_14430_ = (_e5393.z > 0.0001f);
                        }
                        let _e5499 = phi_14430_;
                        phi_27963_ = _e5493;
                        if _e5499 {
                            phi_27961_ = 0f;
                            phi_27960_ = 0i;
                            loop {
                                let _e5501 = phi_27961_;
                                let _e5503 = phi_27960_;
                                local_85 = _e5501;
                                if (_e5503 < _e5001) {
                                    let _e5507 = f32((1i << bitcast<u32>(_e5503)));
                                    let _e5512 = (1f - smoothstep((_e5507 * 15f), (_e5507 * 30f), _e167));
                                    if (_e5512 <= 0f) {
                                        phi_33707_ = _e5501;
                                        continue;
                                    }
                                    let _e5514 = vec2((0.5f * _e5507));
                                    let _e5517 = global.member_13;
                                    let _e5521 = ((_e4931 / _e5514) + fract((_e5517.xy / _e5514)));
                                    let _e5525 = vec3<f32>(_e5521.x, _e5521.y, f32(_e5503));
                                    let _e5531 = textureSampleLevel(global_18, global_17, vec2<f32>(_e5525.x, _e5525.y), i32(_e5525.z), 0f);
                                    phi_33707_ = (_e5501 + (_e5531.y * _e5512));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5536 = phi_33707_;
                                    phi_27961_ = _e5536;
                                    phi_27960_ = (_e5503 + 1i);
                                }
                            }
                            let _e5540 = local_85;
                            phi_27963_ = mix(_e5493, _e5540, _e5393.z);
                        }
                        let _e5543 = phi_27963_;
                        let _e5545 = ((_e5045 & 128u) != 0u);
                        phi_14448_ = _e5545;
                        if _e5545 {
                            phi_14448_ = (_e5393.w > 0.0001f);
                        }
                        let _e5549 = phi_14448_;
                        phi_27967_ = _e5543;
                        if _e5549 {
                            phi_27965_ = 0f;
                            phi_27964_ = 0i;
                            loop {
                                let _e5551 = phi_27965_;
                                let _e5553 = phi_27964_;
                                local_86 = _e5551;
                                if (_e5553 < _e5001) {
                                    let _e5557 = f32((1i << bitcast<u32>(_e5553)));
                                    let _e5562 = (1f - smoothstep((_e5557 * 15f), (_e5557 * 30f), _e167));
                                    if (_e5562 <= 0f) {
                                        phi_33708_ = _e5551;
                                        continue;
                                    }
                                    let _e5564 = vec2((0.5f * _e5557));
                                    let _e5567 = global.member_13;
                                    let _e5571 = ((_e4931 / _e5564) + fract((_e5567.xy / _e5564)));
                                    let _e5575 = vec3<f32>(_e5571.x, _e5571.y, f32(_e5553));
                                    let _e5581 = textureSampleLevel(global_20, global_19, vec2<f32>(_e5575.x, _e5575.y), i32(_e5575.z), 0f);
                                    phi_33708_ = (_e5551 + (_e5581.y * _e5562));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5586 = phi_33708_;
                                    phi_27965_ = _e5586;
                                    phi_27964_ = (_e5553 + 1i);
                                }
                            }
                            let _e5590 = local_86;
                            phi_27967_ = mix(_e5543, _e5590, _e5393.w);
                        }
                        let _e5593 = phi_27967_;
                        phi_27966_ = _e5593;
                    }
                    let _e5595 = phi_27966_;
                    let _e5598 = global.member_7[2u];
                    let _e5602 = global.member_7[3u];
                    phi_28147_ = (_e128 + clamp((_e5595 * _e5598), -(_e5602), _e5602));
                    break;
                }
            }
            let _e5607 = phi_28147_;
            let _e5608 = (_e3577 - vec2<f32>(0f, 0.35f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e5611 = local_87;
                    let _e7673 = local_140;
                    phi_16139_ = _e7673;
                    if _e5611 {
                        let _e5614 = global.member_7[1u];
                        phi_16139_ = (_e5614 < 0.5f);
                    }
                    let _e5617 = phi_16139_;
                    if _e5617 {
                        let _e5620 = global.member_11[0u];
                        phi_30117_ = _e128;
                        phi_30116_ = 0i;
                        loop {
                            let _e5624 = phi_30117_;
                            let _e5626 = phi_30116_;
                            local_143 = _e5624;
                            if (_e5626 < i32(min(_e5620, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e5628 = (_e5626 * 2i);
                                let _e5631 = global.member_12[_e5628];
                                let _e5635 = global.member_12[(_e5628 + 1i)];
                                let _e5636 = _e5631.xy;
                                let _e5642 = max(_e5631.w, 0.001f);
                                let _e5643 = (6.2831855f / _e5642);
                                let _e5652 = global.member_2[0u];
                                let _e5667 = global.member_14[(_e5626 / 4i)][(_e5626 - (i32(floor((f32(_e5626) / f32(4i)))) * 4i))];
                                phi_30117_ = (_e5624 + (_e5631.z * sin((((_e5643 * dot((_e5636 / vec2(max(length(_e5636), 0.0001f))), _e5608)) + (_e5652 * (_e5643 * (sqrt((1.56131f * _e5642)) * _e5635.y)))) + _e5667))));
                                phi_30116_ = (_e5626 + 1i);
                            }
                        }
                        let _e7746 = local_143;
                        phi_30118_ = _e7746;
                        break;
                    }
                    let _e5676 = global.member_7[1u];
                    let _e5678 = i32(min(_e5676, 16f));
                    phi_28149_ = 0f;
                    phi_28148_ = 0i;
                    loop {
                        let _e5680 = phi_28149_;
                        let _e5682 = phi_28148_;
                        local_88 = _e5680;
                        local_141 = _e5680;
                        local_142 = _e5680;
                        if (_e5682 < _e5678) {
                            let _e5686 = f32((1i << bitcast<u32>(_e5682)));
                            let _e5691 = (1f - smoothstep((_e5686 * 15f), (_e5686 * 30f), _e167));
                            if (_e5691 <= 0f) {
                                phi_33709_ = _e5680;
                                continue;
                            }
                            let _e5693 = vec2((0.5f * _e5686));
                            let _e5696 = global.member_13;
                            let _e5700 = ((_e5608 / _e5693) + fract((_e5696.xy / _e5693)));
                            let _e5704 = vec3<f32>(_e5700.x, _e5700.y, f32(_e5682));
                            let _e5710 = textureSampleLevel(global_22, global_21, vec2<f32>(_e5704.x, _e5704.y), i32(_e5704.z), 0f);
                            phi_33709_ = (_e5680 + (_e5710.y * _e5691));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e5715 = phi_33709_;
                            phi_28149_ = _e5715;
                            phi_28148_ = (_e5682 + 1i);
                        }
                    }
                    let _e5719 = global.member_8[0u];
                    let _e5722 = u32((max(_e5719, 0f) + 0.5f));
                    let _e7743 = local_142;
                    phi_29937_ = _e7743;
                    if (_e5722 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e5725 = (_e5722 == 0u);
                                local_93 = _e5725;
                                if _e5725 {
                                    phi_28157_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5728 = global.member_10[0u];
                                let _e5731 = min(i32((_e5728 + 0.5f)), 7i);
                                if (_e5731 <= 0i) {
                                    phi_28157_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e5733 = textureDimensions(global_2, 0i);
                                let _e5736 = f32(vec2<i32>(_e5733).x);
                                phi_28150_ = 0i;
                                loop {
                                    let _e5738 = phi_28150_;
                                    phi_28158_ = vec4<f32>();
                                    phi_28153_ = false;
                                    if (_e5738 < 7i) {
                                        if (_e5738 >= _e5731) {
                                            phi_28158_ = vec4<f32>();
                                            phi_28153_ = false;
                                            break;
                                        }
                                        let _e5743 = global.member_9[_e5738];
                                        let _e5749 = ((_e5608 - _e5743.xy) / vec2((_e5743.z * _e5736)));
                                        let _e5751 = all((_e5749 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_16547_ = _e5751;
                                        if _e5751 {
                                            phi_16547_ = all((_e5749 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e5755 = phi_16547_;
                                        if _e5755 {
                                            let _e5759 = vec3<f32>(_e5749.x, _e5749.y, f32(_e5738));
                                            let _e5765 = textureSampleLevel(global_2, global_1, vec2<f32>(_e5759.x, _e5759.y), i32(_e5759.z), 0f);
                                            phi_28158_ = clamp(_e5765, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_28153_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_28150_ = (_e5738 + 1i);
                                    }
                                }
                                let _e5769 = phi_28158_;
                                let _e5771 = phi_28153_;
                                phi_28157_ = _e5769;
                                if _e5771 {
                                    break;
                                }
                                let _e5772 = (_e5731 - 1i);
                                let _e5775 = global.member_9[_e5772];
                                let _e5782 = clamp(((_e5608 - _e5775.xy) / vec2((_e5775.z * _e5736))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e5786 = vec3<f32>(_e5782.x, _e5782.y, f32(_e5772));
                                let _e5792 = textureSampleLevel(global_2, global_1, vec2<f32>(_e5786.x, _e5786.y), i32(_e5786.z), 0f);
                                phi_28157_ = clamp(_e5792, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e5795 = phi_28157_;
                        let _e5797 = ((_e5722 & 1u) != 0u);
                        phi_16161_ = _e5797;
                        if _e5797 {
                            phi_16161_ = (_e5795.x > 0.0001f);
                        }
                        let _e5801 = phi_16161_;
                        let _e7692 = local_141;
                        phi_29023_ = _e7692;
                        if _e5801 {
                            phi_29021_ = 0f;
                            phi_29020_ = 0i;
                            loop {
                                let _e5803 = phi_29021_;
                                let _e5805 = phi_29020_;
                                local_89 = _e5803;
                                if (_e5805 < _e5678) {
                                    let _e5809 = f32((1i << bitcast<u32>(_e5805)));
                                    let _e5814 = (1f - smoothstep((_e5809 * 15f), (_e5809 * 30f), _e167));
                                    if (_e5814 <= 0f) {
                                        phi_33711_ = _e5803;
                                        continue;
                                    }
                                    let _e5816 = vec2((0.5f * _e5809));
                                    let _e5819 = global.member_13;
                                    let _e5823 = ((_e5608 / _e5816) + fract((_e5819.xy / _e5816)));
                                    let _e5827 = vec3<f32>(_e5823.x, _e5823.y, f32(_e5805));
                                    let _e5833 = textureSampleLevel(global_6, global_5, vec2<f32>(_e5827.x, _e5827.y), i32(_e5827.z), 0f);
                                    phi_33711_ = (_e5803 + (_e5833.y * _e5814));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5838 = phi_33711_;
                                    phi_29021_ = _e5838;
                                    phi_29020_ = (_e5805 + 1i);
                                }
                            }
                            let _e5842 = local_88;
                            let _e5844 = local_89;
                            phi_29023_ = mix(_e5842, _e5844, _e5795.x);
                        }
                        let _e5847 = phi_29023_;
                        let _e5849 = ((_e5722 & 2u) != 0u);
                        phi_16179_ = _e5849;
                        if _e5849 {
                            phi_16179_ = (_e5795.y > 0.0001f);
                        }
                        let _e5853 = phi_16179_;
                        phi_29027_ = _e5847;
                        if _e5853 {
                            phi_29025_ = 0f;
                            phi_29024_ = 0i;
                            loop {
                                let _e5855 = phi_29025_;
                                let _e5857 = phi_29024_;
                                local_90 = _e5855;
                                if (_e5857 < _e5678) {
                                    let _e5861 = f32((1i << bitcast<u32>(_e5857)));
                                    let _e5866 = (1f - smoothstep((_e5861 * 15f), (_e5861 * 30f), _e167));
                                    if (_e5866 <= 0f) {
                                        phi_33712_ = _e5855;
                                        continue;
                                    }
                                    let _e5868 = vec2((0.5f * _e5861));
                                    let _e5871 = global.member_13;
                                    let _e5875 = ((_e5608 / _e5868) + fract((_e5871.xy / _e5868)));
                                    let _e5879 = vec3<f32>(_e5875.x, _e5875.y, f32(_e5857));
                                    let _e5885 = textureSampleLevel(global_8, global_7, vec2<f32>(_e5879.x, _e5879.y), i32(_e5879.z), 0f);
                                    phi_33712_ = (_e5855 + (_e5885.y * _e5866));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5890 = phi_33712_;
                                    phi_29025_ = _e5890;
                                    phi_29024_ = (_e5857 + 1i);
                                }
                            }
                            let _e5894 = local_90;
                            phi_29027_ = mix(_e5847, _e5894, _e5795.y);
                        }
                        let _e5897 = phi_29027_;
                        let _e5899 = ((_e5722 & 4u) != 0u);
                        phi_16197_ = _e5899;
                        if _e5899 {
                            phi_16197_ = (_e5795.z > 0.0001f);
                        }
                        let _e5903 = phi_16197_;
                        phi_29031_ = _e5897;
                        if _e5903 {
                            phi_29029_ = 0f;
                            phi_29028_ = 0i;
                            loop {
                                let _e5905 = phi_29029_;
                                let _e5907 = phi_29028_;
                                local_91 = _e5905;
                                if (_e5907 < _e5678) {
                                    let _e5911 = f32((1i << bitcast<u32>(_e5907)));
                                    let _e5916 = (1f - smoothstep((_e5911 * 15f), (_e5911 * 30f), _e167));
                                    if (_e5916 <= 0f) {
                                        phi_33713_ = _e5905;
                                        continue;
                                    }
                                    let _e5918 = vec2((0.5f * _e5911));
                                    let _e5921 = global.member_13;
                                    let _e5925 = ((_e5608 / _e5918) + fract((_e5921.xy / _e5918)));
                                    let _e5929 = vec3<f32>(_e5925.x, _e5925.y, f32(_e5907));
                                    let _e5935 = textureSampleLevel(global_10, global_9, vec2<f32>(_e5929.x, _e5929.y), i32(_e5929.z), 0f);
                                    phi_33713_ = (_e5905 + (_e5935.y * _e5916));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5940 = phi_33713_;
                                    phi_29029_ = _e5940;
                                    phi_29028_ = (_e5907 + 1i);
                                }
                            }
                            let _e5944 = local_91;
                            phi_29031_ = mix(_e5897, _e5944, _e5795.z);
                        }
                        let _e5947 = phi_29031_;
                        let _e5949 = ((_e5722 & 8u) != 0u);
                        phi_16215_ = _e5949;
                        if _e5949 {
                            phi_16215_ = (_e5795.w > 0.0001f);
                        }
                        let _e5953 = phi_16215_;
                        phi_29917_ = _e5947;
                        if _e5953 {
                            phi_29033_ = 0f;
                            phi_29032_ = 0i;
                            loop {
                                let _e5955 = phi_29033_;
                                let _e5957 = phi_29032_;
                                local_92 = _e5955;
                                if (_e5957 < _e5678) {
                                    let _e5961 = f32((1i << bitcast<u32>(_e5957)));
                                    let _e5966 = (1f - smoothstep((_e5961 * 15f), (_e5961 * 30f), _e167));
                                    if (_e5966 <= 0f) {
                                        phi_33714_ = _e5955;
                                        continue;
                                    }
                                    let _e5968 = vec2((0.5f * _e5961));
                                    let _e5971 = global.member_13;
                                    let _e5975 = ((_e5608 / _e5968) + fract((_e5971.xy / _e5968)));
                                    let _e5979 = vec3<f32>(_e5975.x, _e5975.y, f32(_e5957));
                                    let _e5985 = textureSampleLevel(global_12, global_11, vec2<f32>(_e5979.x, _e5979.y), i32(_e5979.z), 0f);
                                    phi_33714_ = (_e5955 + (_e5985.y * _e5966));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e5990 = phi_33714_;
                                    phi_29033_ = _e5990;
                                    phi_29032_ = (_e5957 + 1i);
                                }
                            }
                            let _e5994 = local_92;
                            phi_29917_ = mix(_e5947, _e5994, _e5795.w);
                        }
                        let _e5997 = phi_29917_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e6000 = local_93;
                                if _e6000 {
                                    phi_29041_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6003 = global.member_10[0u];
                                let _e6006 = min(i32((_e6003 + 0.5f)), 7i);
                                if (_e6006 <= 0i) {
                                    phi_29041_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6008 = textureDimensions(global_2, 0i);
                                let _e6011 = f32(vec2<i32>(_e6008).x);
                                phi_29034_ = 0i;
                                loop {
                                    let _e6013 = phi_29034_;
                                    phi_29042_ = vec4<f32>();
                                    phi_29037_ = false;
                                    if (_e6013 < 7i) {
                                        if (_e6013 >= _e6006) {
                                            phi_29042_ = vec4<f32>();
                                            phi_29037_ = false;
                                            break;
                                        }
                                        let _e6018 = global.member_9[_e6013];
                                        let _e6024 = ((_e5608 - _e6018.xy) / vec2((_e6018.z * _e6011)));
                                        let _e6026 = all((_e6024 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_17274_ = _e6026;
                                        if _e6026 {
                                            phi_17274_ = all((_e6024 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e6030 = phi_17274_;
                                        if _e6030 {
                                            let _e6034 = vec3<f32>(_e6024.x, _e6024.y, f32(_e6013));
                                            let _e6040 = textureSampleLevel(global_4, global_3, vec2<f32>(_e6034.x, _e6034.y), i32(_e6034.z), 0f);
                                            phi_29042_ = clamp(_e6040, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_29037_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_29034_ = (_e6013 + 1i);
                                    }
                                }
                                let _e6044 = phi_29042_;
                                let _e6046 = phi_29037_;
                                phi_29041_ = _e6044;
                                if _e6046 {
                                    break;
                                }
                                let _e6047 = (_e6006 - 1i);
                                let _e6050 = global.member_9[_e6047];
                                let _e6057 = clamp(((_e5608 - _e6050.xy) / vec2((_e6050.z * _e6011))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e6061 = vec3<f32>(_e6057.x, _e6057.y, f32(_e6047));
                                let _e6067 = textureSampleLevel(global_4, global_3, vec2<f32>(_e6061.x, _e6061.y), i32(_e6061.z), 0f);
                                phi_29041_ = clamp(_e6067, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e6070 = phi_29041_;
                        let _e6072 = ((_e5722 & 16u) != 0u);
                        phi_16235_ = _e6072;
                        if _e6072 {
                            phi_16235_ = (_e6070.x > 0.0001f);
                        }
                        let _e6076 = phi_16235_;
                        phi_29926_ = _e5997;
                        if _e6076 {
                            phi_29924_ = 0f;
                            phi_29923_ = 0i;
                            loop {
                                let _e6078 = phi_29924_;
                                let _e6080 = phi_29923_;
                                local_94 = _e6078;
                                if (_e6080 < _e5678) {
                                    let _e6084 = f32((1i << bitcast<u32>(_e6080)));
                                    let _e6089 = (1f - smoothstep((_e6084 * 15f), (_e6084 * 30f), _e167));
                                    if (_e6089 <= 0f) {
                                        phi_33748_ = _e6078;
                                        continue;
                                    }
                                    let _e6091 = vec2((0.5f * _e6084));
                                    let _e6094 = global.member_13;
                                    let _e6098 = ((_e5608 / _e6091) + fract((_e6094.xy / _e6091)));
                                    let _e6102 = vec3<f32>(_e6098.x, _e6098.y, f32(_e6080));
                                    let _e6108 = textureSampleLevel(global_14, global_13, vec2<f32>(_e6102.x, _e6102.y), i32(_e6102.z), 0f);
                                    phi_33748_ = (_e6078 + (_e6108.y * _e6089));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6113 = phi_33748_;
                                    phi_29924_ = _e6113;
                                    phi_29923_ = (_e6080 + 1i);
                                }
                            }
                            let _e6117 = local_94;
                            phi_29926_ = mix(_e5997, _e6117, _e6070.x);
                        }
                        let _e6120 = phi_29926_;
                        let _e6122 = ((_e5722 & 32u) != 0u);
                        phi_16253_ = _e6122;
                        if _e6122 {
                            phi_16253_ = (_e6070.y > 0.0001f);
                        }
                        let _e6126 = phi_16253_;
                        phi_29930_ = _e6120;
                        if _e6126 {
                            phi_29928_ = 0f;
                            phi_29927_ = 0i;
                            loop {
                                let _e6128 = phi_29928_;
                                let _e6130 = phi_29927_;
                                local_95 = _e6128;
                                if (_e6130 < _e5678) {
                                    let _e6134 = f32((1i << bitcast<u32>(_e6130)));
                                    let _e6139 = (1f - smoothstep((_e6134 * 15f), (_e6134 * 30f), _e167));
                                    if (_e6139 <= 0f) {
                                        phi_33749_ = _e6128;
                                        continue;
                                    }
                                    let _e6141 = vec2((0.5f * _e6134));
                                    let _e6144 = global.member_13;
                                    let _e6148 = ((_e5608 / _e6141) + fract((_e6144.xy / _e6141)));
                                    let _e6152 = vec3<f32>(_e6148.x, _e6148.y, f32(_e6130));
                                    let _e6158 = textureSampleLevel(global_16, global_15, vec2<f32>(_e6152.x, _e6152.y), i32(_e6152.z), 0f);
                                    phi_33749_ = (_e6128 + (_e6158.y * _e6139));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6163 = phi_33749_;
                                    phi_29928_ = _e6163;
                                    phi_29927_ = (_e6130 + 1i);
                                }
                            }
                            let _e6167 = local_95;
                            phi_29930_ = mix(_e6120, _e6167, _e6070.y);
                        }
                        let _e6170 = phi_29930_;
                        let _e6172 = ((_e5722 & 64u) != 0u);
                        phi_16271_ = _e6172;
                        if _e6172 {
                            phi_16271_ = (_e6070.z > 0.0001f);
                        }
                        let _e6176 = phi_16271_;
                        phi_29934_ = _e6170;
                        if _e6176 {
                            phi_29932_ = 0f;
                            phi_29931_ = 0i;
                            loop {
                                let _e6178 = phi_29932_;
                                let _e6180 = phi_29931_;
                                local_96 = _e6178;
                                if (_e6180 < _e5678) {
                                    let _e6184 = f32((1i << bitcast<u32>(_e6180)));
                                    let _e6189 = (1f - smoothstep((_e6184 * 15f), (_e6184 * 30f), _e167));
                                    if (_e6189 <= 0f) {
                                        phi_33750_ = _e6178;
                                        continue;
                                    }
                                    let _e6191 = vec2((0.5f * _e6184));
                                    let _e6194 = global.member_13;
                                    let _e6198 = ((_e5608 / _e6191) + fract((_e6194.xy / _e6191)));
                                    let _e6202 = vec3<f32>(_e6198.x, _e6198.y, f32(_e6180));
                                    let _e6208 = textureSampleLevel(global_18, global_17, vec2<f32>(_e6202.x, _e6202.y), i32(_e6202.z), 0f);
                                    phi_33750_ = (_e6178 + (_e6208.y * _e6189));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6213 = phi_33750_;
                                    phi_29932_ = _e6213;
                                    phi_29931_ = (_e6180 + 1i);
                                }
                            }
                            let _e6217 = local_96;
                            phi_29934_ = mix(_e6170, _e6217, _e6070.z);
                        }
                        let _e6220 = phi_29934_;
                        let _e6222 = ((_e5722 & 128u) != 0u);
                        phi_16289_ = _e6222;
                        if _e6222 {
                            phi_16289_ = (_e6070.w > 0.0001f);
                        }
                        let _e6226 = phi_16289_;
                        phi_29938_ = _e6220;
                        if _e6226 {
                            phi_29936_ = 0f;
                            phi_29935_ = 0i;
                            loop {
                                let _e6228 = phi_29936_;
                                let _e6230 = phi_29935_;
                                local_97 = _e6228;
                                if (_e6230 < _e5678) {
                                    let _e6234 = f32((1i << bitcast<u32>(_e6230)));
                                    let _e6239 = (1f - smoothstep((_e6234 * 15f), (_e6234 * 30f), _e167));
                                    if (_e6239 <= 0f) {
                                        phi_33751_ = _e6228;
                                        continue;
                                    }
                                    let _e6241 = vec2((0.5f * _e6234));
                                    let _e6244 = global.member_13;
                                    let _e6248 = ((_e5608 / _e6241) + fract((_e6244.xy / _e6241)));
                                    let _e6252 = vec3<f32>(_e6248.x, _e6248.y, f32(_e6230));
                                    let _e6258 = textureSampleLevel(global_20, global_19, vec2<f32>(_e6252.x, _e6252.y), i32(_e6252.z), 0f);
                                    phi_33751_ = (_e6228 + (_e6258.y * _e6239));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6263 = phi_33751_;
                                    phi_29936_ = _e6263;
                                    phi_29935_ = (_e6230 + 1i);
                                }
                            }
                            let _e6267 = local_97;
                            phi_29938_ = mix(_e6220, _e6267, _e6070.w);
                        }
                        let _e6270 = phi_29938_;
                        phi_29937_ = _e6270;
                    }
                    let _e6272 = phi_29937_;
                    let _e6275 = global.member_7[2u];
                    let _e6279 = global.member_7[3u];
                    phi_30118_ = (_e128 + clamp((_e6272 * _e6275), -(_e6279), _e6279));
                    break;
                }
            }
            let _e6284 = phi_30118_;
            let _e6285 = (_e3577 + vec2<f32>(0f, 0.35f));
            switch bitcast<i32>(0u) {
                default: {
                    let _e6288 = local_98;
                    let _e7750 = local_144;
                    phi_17980_ = _e7750;
                    if _e6288 {
                        let _e6291 = global.member_7[1u];
                        phi_17980_ = (_e6291 < 0.5f);
                    }
                    let _e6294 = phi_17980_;
                    if _e6294 {
                        let _e6297 = global.member_11[0u];
                        phi_32300_ = _e128;
                        phi_32299_ = 0i;
                        loop {
                            let _e6301 = phi_32300_;
                            let _e6303 = phi_32299_;
                            local_147 = _e6301;
                            if (_e6303 < i32(min(_e6297, 16f))) {
                                continue;
                            } else {
                                break;
                            }
                            continuing {
                                let _e6305 = (_e6303 * 2i);
                                let _e6308 = global.member_12[_e6305];
                                let _e6312 = global.member_12[(_e6305 + 1i)];
                                let _e6313 = _e6308.xy;
                                let _e6319 = max(_e6308.w, 0.001f);
                                let _e6320 = (6.2831855f / _e6319);
                                let _e6329 = global.member_2[0u];
                                let _e6344 = global.member_14[(_e6303 / 4i)][(_e6303 - (i32(floor((f32(_e6303) / f32(4i)))) * 4i))];
                                phi_32300_ = (_e6301 + (_e6308.z * sin((((_e6320 * dot((_e6313 / vec2(max(length(_e6313), 0.0001f))), _e6285)) + (_e6329 * (_e6320 * (sqrt((1.56131f * _e6319)) * _e6312.y)))) + _e6344))));
                                phi_32299_ = (_e6303 + 1i);
                            }
                        }
                        let _e7823 = local_147;
                        phi_32301_ = _e7823;
                        break;
                    }
                    let _e6353 = global.member_7[1u];
                    let _e6355 = i32(min(_e6353, 16f));
                    phi_30120_ = 0f;
                    phi_30119_ = 0i;
                    loop {
                        let _e6357 = phi_30120_;
                        let _e6359 = phi_30119_;
                        local_99 = _e6357;
                        local_145 = _e6357;
                        local_146 = _e6357;
                        if (_e6359 < _e6355) {
                            let _e6363 = f32((1i << bitcast<u32>(_e6359)));
                            let _e6368 = (1f - smoothstep((_e6363 * 15f), (_e6363 * 30f), _e167));
                            if (_e6368 <= 0f) {
                                phi_33752_ = _e6357;
                                continue;
                            }
                            let _e6370 = vec2((0.5f * _e6363));
                            let _e6373 = global.member_13;
                            let _e6377 = ((_e6285 / _e6370) + fract((_e6373.xy / _e6370)));
                            let _e6381 = vec3<f32>(_e6377.x, _e6377.y, f32(_e6359));
                            let _e6387 = textureSampleLevel(global_22, global_21, vec2<f32>(_e6381.x, _e6381.y), i32(_e6381.z), 0f);
                            phi_33752_ = (_e6357 + (_e6387.y * _e6368));
                            continue;
                        } else {
                            break;
                        }
                        continuing {
                            let _e6392 = phi_33752_;
                            phi_30120_ = _e6392;
                            phi_30119_ = (_e6359 + 1i);
                        }
                    }
                    let _e6396 = global.member_8[0u];
                    let _e6399 = u32((max(_e6396, 0f) + 0.5f));
                    let _e7820 = local_146;
                    phi_32120_ = _e7820;
                    if (_e6399 != 0u) {
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e6402 = (_e6399 == 0u);
                                local_104 = _e6402;
                                if _e6402 {
                                    phi_30128_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6405 = global.member_10[0u];
                                let _e6408 = min(i32((_e6405 + 0.5f)), 7i);
                                if (_e6408 <= 0i) {
                                    phi_30128_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6410 = textureDimensions(global_2, 0i);
                                let _e6413 = f32(vec2<i32>(_e6410).x);
                                phi_30121_ = 0i;
                                loop {
                                    let _e6415 = phi_30121_;
                                    phi_30129_ = vec4<f32>();
                                    phi_30124_ = false;
                                    if (_e6415 < 7i) {
                                        if (_e6415 >= _e6408) {
                                            phi_30129_ = vec4<f32>();
                                            phi_30124_ = false;
                                            break;
                                        }
                                        let _e6420 = global.member_9[_e6415];
                                        let _e6426 = ((_e6285 - _e6420.xy) / vec2((_e6420.z * _e6413)));
                                        let _e6428 = all((_e6426 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_18388_ = _e6428;
                                        if _e6428 {
                                            phi_18388_ = all((_e6426 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e6432 = phi_18388_;
                                        if _e6432 {
                                            let _e6436 = vec3<f32>(_e6426.x, _e6426.y, f32(_e6415));
                                            let _e6442 = textureSampleLevel(global_2, global_1, vec2<f32>(_e6436.x, _e6436.y), i32(_e6436.z), 0f);
                                            phi_30129_ = clamp(_e6442, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_30124_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_30121_ = (_e6415 + 1i);
                                    }
                                }
                                let _e6446 = phi_30129_;
                                let _e6448 = phi_30124_;
                                phi_30128_ = _e6446;
                                if _e6448 {
                                    break;
                                }
                                let _e6449 = (_e6408 - 1i);
                                let _e6452 = global.member_9[_e6449];
                                let _e6459 = clamp(((_e6285 - _e6452.xy) / vec2((_e6452.z * _e6413))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e6463 = vec3<f32>(_e6459.x, _e6459.y, f32(_e6449));
                                let _e6469 = textureSampleLevel(global_2, global_1, vec2<f32>(_e6463.x, _e6463.y), i32(_e6463.z), 0f);
                                phi_30128_ = clamp(_e6469, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e6472 = phi_30128_;
                        let _e6474 = ((_e6399 & 1u) != 0u);
                        phi_18002_ = _e6474;
                        if _e6474 {
                            phi_18002_ = (_e6472.x > 0.0001f);
                        }
                        let _e6478 = phi_18002_;
                        let _e7769 = local_145;
                        phi_31100_ = _e7769;
                        if _e6478 {
                            phi_31098_ = 0f;
                            phi_31097_ = 0i;
                            loop {
                                let _e6480 = phi_31098_;
                                let _e6482 = phi_31097_;
                                local_100 = _e6480;
                                if (_e6482 < _e6355) {
                                    let _e6486 = f32((1i << bitcast<u32>(_e6482)));
                                    let _e6491 = (1f - smoothstep((_e6486 * 15f), (_e6486 * 30f), _e167));
                                    if (_e6491 <= 0f) {
                                        phi_33754_ = _e6480;
                                        continue;
                                    }
                                    let _e6493 = vec2((0.5f * _e6486));
                                    let _e6496 = global.member_13;
                                    let _e6500 = ((_e6285 / _e6493) + fract((_e6496.xy / _e6493)));
                                    let _e6504 = vec3<f32>(_e6500.x, _e6500.y, f32(_e6482));
                                    let _e6510 = textureSampleLevel(global_6, global_5, vec2<f32>(_e6504.x, _e6504.y), i32(_e6504.z), 0f);
                                    phi_33754_ = (_e6480 + (_e6510.y * _e6491));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6515 = phi_33754_;
                                    phi_31098_ = _e6515;
                                    phi_31097_ = (_e6482 + 1i);
                                }
                            }
                            let _e6519 = local_99;
                            let _e6521 = local_100;
                            phi_31100_ = mix(_e6519, _e6521, _e6472.x);
                        }
                        let _e6524 = phi_31100_;
                        let _e6526 = ((_e6399 & 2u) != 0u);
                        phi_18020_ = _e6526;
                        if _e6526 {
                            phi_18020_ = (_e6472.y > 0.0001f);
                        }
                        let _e6530 = phi_18020_;
                        phi_31104_ = _e6524;
                        if _e6530 {
                            phi_31102_ = 0f;
                            phi_31101_ = 0i;
                            loop {
                                let _e6532 = phi_31102_;
                                let _e6534 = phi_31101_;
                                local_101 = _e6532;
                                if (_e6534 < _e6355) {
                                    let _e6538 = f32((1i << bitcast<u32>(_e6534)));
                                    let _e6543 = (1f - smoothstep((_e6538 * 15f), (_e6538 * 30f), _e167));
                                    if (_e6543 <= 0f) {
                                        phi_33755_ = _e6532;
                                        continue;
                                    }
                                    let _e6545 = vec2((0.5f * _e6538));
                                    let _e6548 = global.member_13;
                                    let _e6552 = ((_e6285 / _e6545) + fract((_e6548.xy / _e6545)));
                                    let _e6556 = vec3<f32>(_e6552.x, _e6552.y, f32(_e6534));
                                    let _e6562 = textureSampleLevel(global_8, global_7, vec2<f32>(_e6556.x, _e6556.y), i32(_e6556.z), 0f);
                                    phi_33755_ = (_e6532 + (_e6562.y * _e6543));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6567 = phi_33755_;
                                    phi_31102_ = _e6567;
                                    phi_31101_ = (_e6534 + 1i);
                                }
                            }
                            let _e6571 = local_101;
                            phi_31104_ = mix(_e6524, _e6571, _e6472.y);
                        }
                        let _e6574 = phi_31104_;
                        let _e6576 = ((_e6399 & 4u) != 0u);
                        phi_18038_ = _e6576;
                        if _e6576 {
                            phi_18038_ = (_e6472.z > 0.0001f);
                        }
                        let _e6580 = phi_18038_;
                        phi_31108_ = _e6574;
                        if _e6580 {
                            phi_31106_ = 0f;
                            phi_31105_ = 0i;
                            loop {
                                let _e6582 = phi_31106_;
                                let _e6584 = phi_31105_;
                                local_102 = _e6582;
                                if (_e6584 < _e6355) {
                                    let _e6588 = f32((1i << bitcast<u32>(_e6584)));
                                    let _e6593 = (1f - smoothstep((_e6588 * 15f), (_e6588 * 30f), _e167));
                                    if (_e6593 <= 0f) {
                                        phi_33756_ = _e6582;
                                        continue;
                                    }
                                    let _e6595 = vec2((0.5f * _e6588));
                                    let _e6598 = global.member_13;
                                    let _e6602 = ((_e6285 / _e6595) + fract((_e6598.xy / _e6595)));
                                    let _e6606 = vec3<f32>(_e6602.x, _e6602.y, f32(_e6584));
                                    let _e6612 = textureSampleLevel(global_10, global_9, vec2<f32>(_e6606.x, _e6606.y), i32(_e6606.z), 0f);
                                    phi_33756_ = (_e6582 + (_e6612.y * _e6593));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6617 = phi_33756_;
                                    phi_31106_ = _e6617;
                                    phi_31105_ = (_e6584 + 1i);
                                }
                            }
                            let _e6621 = local_102;
                            phi_31108_ = mix(_e6574, _e6621, _e6472.z);
                        }
                        let _e6624 = phi_31108_;
                        let _e6626 = ((_e6399 & 8u) != 0u);
                        phi_18056_ = _e6626;
                        if _e6626 {
                            phi_18056_ = (_e6472.w > 0.0001f);
                        }
                        let _e6630 = phi_18056_;
                        phi_32100_ = _e6624;
                        if _e6630 {
                            phi_31110_ = 0f;
                            phi_31109_ = 0i;
                            loop {
                                let _e6632 = phi_31110_;
                                let _e6634 = phi_31109_;
                                local_103 = _e6632;
                                if (_e6634 < _e6355) {
                                    let _e6638 = f32((1i << bitcast<u32>(_e6634)));
                                    let _e6643 = (1f - smoothstep((_e6638 * 15f), (_e6638 * 30f), _e167));
                                    if (_e6643 <= 0f) {
                                        phi_33757_ = _e6632;
                                        continue;
                                    }
                                    let _e6645 = vec2((0.5f * _e6638));
                                    let _e6648 = global.member_13;
                                    let _e6652 = ((_e6285 / _e6645) + fract((_e6648.xy / _e6645)));
                                    let _e6656 = vec3<f32>(_e6652.x, _e6652.y, f32(_e6634));
                                    let _e6662 = textureSampleLevel(global_12, global_11, vec2<f32>(_e6656.x, _e6656.y), i32(_e6656.z), 0f);
                                    phi_33757_ = (_e6632 + (_e6662.y * _e6643));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6667 = phi_33757_;
                                    phi_31110_ = _e6667;
                                    phi_31109_ = (_e6634 + 1i);
                                }
                            }
                            let _e6671 = local_103;
                            phi_32100_ = mix(_e6624, _e6671, _e6472.w);
                        }
                        let _e6674 = phi_32100_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e6677 = local_104;
                                if _e6677 {
                                    phi_31118_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6680 = global.member_10[0u];
                                let _e6683 = min(i32((_e6680 + 0.5f)), 7i);
                                if (_e6683 <= 0i) {
                                    phi_31118_ = vec4<f32>(0f, 0f, 0f, 0f);
                                    break;
                                }
                                let _e6685 = textureDimensions(global_2, 0i);
                                let _e6688 = f32(vec2<i32>(_e6685).x);
                                phi_31111_ = 0i;
                                loop {
                                    let _e6690 = phi_31111_;
                                    phi_31119_ = vec4<f32>();
                                    phi_31114_ = false;
                                    if (_e6690 < 7i) {
                                        if (_e6690 >= _e6683) {
                                            phi_31119_ = vec4<f32>();
                                            phi_31114_ = false;
                                            break;
                                        }
                                        let _e6695 = global.member_9[_e6690];
                                        let _e6701 = ((_e6285 - _e6695.xy) / vec2((_e6695.z * _e6688)));
                                        let _e6703 = all((_e6701 >= vec2<f32>(0.04f, 0.04f)));
                                        phi_19115_ = _e6703;
                                        if _e6703 {
                                            phi_19115_ = all((_e6701 <= vec2<f32>(0.96f, 0.96f)));
                                        }
                                        let _e6707 = phi_19115_;
                                        if _e6707 {
                                            let _e6711 = vec3<f32>(_e6701.x, _e6701.y, f32(_e6690));
                                            let _e6717 = textureSampleLevel(global_4, global_3, vec2<f32>(_e6711.x, _e6711.y), i32(_e6711.z), 0f);
                                            phi_31119_ = clamp(_e6717, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                            phi_31114_ = true;
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_31111_ = (_e6690 + 1i);
                                    }
                                }
                                let _e6721 = phi_31119_;
                                let _e6723 = phi_31114_;
                                phi_31118_ = _e6721;
                                if _e6723 {
                                    break;
                                }
                                let _e6724 = (_e6683 - 1i);
                                let _e6727 = global.member_9[_e6724];
                                let _e6734 = clamp(((_e6285 - _e6727.xy) / vec2((_e6727.z * _e6688))), vec2<f32>(0f, 0f), vec2<f32>(1f, 1f));
                                let _e6738 = vec3<f32>(_e6734.x, _e6734.y, f32(_e6724));
                                let _e6744 = textureSampleLevel(global_4, global_3, vec2<f32>(_e6738.x, _e6738.y), i32(_e6738.z), 0f);
                                phi_31118_ = clamp(_e6744, vec4<f32>(0f, 0f, 0f, 0f), vec4<f32>(1f, 1f, 1f, 1f));
                                break;
                            }
                        }
                        let _e6747 = phi_31118_;
                        let _e6749 = ((_e6399 & 16u) != 0u);
                        phi_18076_ = _e6749;
                        if _e6749 {
                            phi_18076_ = (_e6747.x > 0.0001f);
                        }
                        let _e6753 = phi_18076_;
                        phi_32109_ = _e6674;
                        if _e6753 {
                            phi_32107_ = 0f;
                            phi_32106_ = 0i;
                            loop {
                                let _e6755 = phi_32107_;
                                let _e6757 = phi_32106_;
                                local_105 = _e6755;
                                if (_e6757 < _e6355) {
                                    let _e6761 = f32((1i << bitcast<u32>(_e6757)));
                                    let _e6766 = (1f - smoothstep((_e6761 * 15f), (_e6761 * 30f), _e167));
                                    if (_e6766 <= 0f) {
                                        phi_33791_ = _e6755;
                                        continue;
                                    }
                                    let _e6768 = vec2((0.5f * _e6761));
                                    let _e6771 = global.member_13;
                                    let _e6775 = ((_e6285 / _e6768) + fract((_e6771.xy / _e6768)));
                                    let _e6779 = vec3<f32>(_e6775.x, _e6775.y, f32(_e6757));
                                    let _e6785 = textureSampleLevel(global_14, global_13, vec2<f32>(_e6779.x, _e6779.y), i32(_e6779.z), 0f);
                                    phi_33791_ = (_e6755 + (_e6785.y * _e6766));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6790 = phi_33791_;
                                    phi_32107_ = _e6790;
                                    phi_32106_ = (_e6757 + 1i);
                                }
                            }
                            let _e6794 = local_105;
                            phi_32109_ = mix(_e6674, _e6794, _e6747.x);
                        }
                        let _e6797 = phi_32109_;
                        let _e6799 = ((_e6399 & 32u) != 0u);
                        phi_18094_ = _e6799;
                        if _e6799 {
                            phi_18094_ = (_e6747.y > 0.0001f);
                        }
                        let _e6803 = phi_18094_;
                        phi_32113_ = _e6797;
                        if _e6803 {
                            phi_32111_ = 0f;
                            phi_32110_ = 0i;
                            loop {
                                let _e6805 = phi_32111_;
                                let _e6807 = phi_32110_;
                                local_106 = _e6805;
                                if (_e6807 < _e6355) {
                                    let _e6811 = f32((1i << bitcast<u32>(_e6807)));
                                    let _e6816 = (1f - smoothstep((_e6811 * 15f), (_e6811 * 30f), _e167));
                                    if (_e6816 <= 0f) {
                                        phi_33792_ = _e6805;
                                        continue;
                                    }
                                    let _e6818 = vec2((0.5f * _e6811));
                                    let _e6821 = global.member_13;
                                    let _e6825 = ((_e6285 / _e6818) + fract((_e6821.xy / _e6818)));
                                    let _e6829 = vec3<f32>(_e6825.x, _e6825.y, f32(_e6807));
                                    let _e6835 = textureSampleLevel(global_16, global_15, vec2<f32>(_e6829.x, _e6829.y), i32(_e6829.z), 0f);
                                    phi_33792_ = (_e6805 + (_e6835.y * _e6816));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6840 = phi_33792_;
                                    phi_32111_ = _e6840;
                                    phi_32110_ = (_e6807 + 1i);
                                }
                            }
                            let _e6844 = local_106;
                            phi_32113_ = mix(_e6797, _e6844, _e6747.y);
                        }
                        let _e6847 = phi_32113_;
                        let _e6849 = ((_e6399 & 64u) != 0u);
                        phi_18112_ = _e6849;
                        if _e6849 {
                            phi_18112_ = (_e6747.z > 0.0001f);
                        }
                        let _e6853 = phi_18112_;
                        phi_32117_ = _e6847;
                        if _e6853 {
                            phi_32115_ = 0f;
                            phi_32114_ = 0i;
                            loop {
                                let _e6855 = phi_32115_;
                                let _e6857 = phi_32114_;
                                local_107 = _e6855;
                                if (_e6857 < _e6355) {
                                    let _e6861 = f32((1i << bitcast<u32>(_e6857)));
                                    let _e6866 = (1f - smoothstep((_e6861 * 15f), (_e6861 * 30f), _e167));
                                    if (_e6866 <= 0f) {
                                        phi_33793_ = _e6855;
                                        continue;
                                    }
                                    let _e6868 = vec2((0.5f * _e6861));
                                    let _e6871 = global.member_13;
                                    let _e6875 = ((_e6285 / _e6868) + fract((_e6871.xy / _e6868)));
                                    let _e6879 = vec3<f32>(_e6875.x, _e6875.y, f32(_e6857));
                                    let _e6885 = textureSampleLevel(global_18, global_17, vec2<f32>(_e6879.x, _e6879.y), i32(_e6879.z), 0f);
                                    phi_33793_ = (_e6855 + (_e6885.y * _e6866));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6890 = phi_33793_;
                                    phi_32115_ = _e6890;
                                    phi_32114_ = (_e6857 + 1i);
                                }
                            }
                            let _e6894 = local_107;
                            phi_32117_ = mix(_e6847, _e6894, _e6747.z);
                        }
                        let _e6897 = phi_32117_;
                        let _e6899 = ((_e6399 & 128u) != 0u);
                        phi_18130_ = _e6899;
                        if _e6899 {
                            phi_18130_ = (_e6747.w > 0.0001f);
                        }
                        let _e6903 = phi_18130_;
                        phi_32121_ = _e6897;
                        if _e6903 {
                            phi_32119_ = 0f;
                            phi_32118_ = 0i;
                            loop {
                                let _e6905 = phi_32119_;
                                let _e6907 = phi_32118_;
                                local_108 = _e6905;
                                if (_e6907 < _e6355) {
                                    let _e6911 = f32((1i << bitcast<u32>(_e6907)));
                                    let _e6916 = (1f - smoothstep((_e6911 * 15f), (_e6911 * 30f), _e167));
                                    if (_e6916 <= 0f) {
                                        phi_33794_ = _e6905;
                                        continue;
                                    }
                                    let _e6918 = vec2((0.5f * _e6911));
                                    let _e6921 = global.member_13;
                                    let _e6925 = ((_e6285 / _e6918) + fract((_e6921.xy / _e6918)));
                                    let _e6929 = vec3<f32>(_e6925.x, _e6925.y, f32(_e6907));
                                    let _e6935 = textureSampleLevel(global_20, global_19, vec2<f32>(_e6929.x, _e6929.y), i32(_e6929.z), 0f);
                                    phi_33794_ = (_e6905 + (_e6935.y * _e6916));
                                    continue;
                                } else {
                                    break;
                                }
                                continuing {
                                    let _e6940 = phi_33794_;
                                    phi_32119_ = _e6940;
                                    phi_32118_ = (_e6907 + 1i);
                                }
                            }
                            let _e6944 = local_108;
                            phi_32121_ = mix(_e6897, _e6944, _e6747.w);
                        }
                        let _e6947 = phi_32121_;
                        phi_32120_ = _e6947;
                    }
                    let _e6949 = phi_32120_;
                    let _e6952 = global.member_7[2u];
                    let _e6956 = global.member_7[3u];
                    phi_32301_ = (_e128 + clamp((_e6949 * _e6952), -(_e6956), _e6956));
                    break;
                }
            }
            let _e6961 = phi_32301_;
            let _e6968 = smoothstep(0.02f, 0.18f, reflect(_e3566, normalize(vec3<f32>((_e4930 - _e5607), 0.7f, (_e6284 - _e6961)))).y);
            let _e6969 = (_e122.y - _e4253);
            let _e6973 = global.member_6[1u];
            let _e6982 = global.member_6[2u];
            let _e6987 = (((1f - smoothstep(0f, max(max(_e6973, 0f), 0.001f), _e6969)) * exp((-(max(_e6969, 0f)) * max(_e6982, 0.01f)))) * smoothstep(0.08f, 0.24f, _e6969));
            let _e6989 = smoothstep(0.02f, 0.16f, _e171.y);
            phi_33364_ = _e103;
            if ((((_e6987 > 0.001f) && (_e162 > 0.001f)) && (_e6968 > 0.001f)) && (_e6989 > 0.001f)) {
                let _e6999 = global.member_5[0u];
                let _e7001 = (1f / max(_e6999, 0.001f));
                let _e7004 = global.member_2[0u];
                let _e7012 = global.member_15;
                let _e7015 = textureSampleLevel(global_30, global_29, (((_e3577 * _e7001) + vec2<f32>(((0.044f * _e7004) + 17.16f), (-0.169f * _e7004))) + _e7012.xy), 0f);
                let _e7025 = textureSampleLevel(global_30, global_29, ((((_e3577 * 1.37f) * _e7001) + vec2<f32>((0.248f * _e7004), (0.117f * _e7004))) + _e7012.zw), 0f);
                let _e7030 = global.member_5[1u];
                let _e7034 = global.member_5[2u];
                let _e7041 = global.member_6[0u];
                phi_33364_ = (_e103 * max(vec3<f32>(0f, 0f, 0f), vec3((1f + ((((_e7015.z * _e7025.z) - _e7030) * _e7034) * ((((_e6987 * _e162) * _e6968) * _e6989) * max(_e7041, 0f)))))));
            }
            let _e7050 = phi_33364_;
            global_28 = vec4<f32>(_e7050.x, _e7050.y, _e7050.z, 1f);
            break;
        }
    }
    return;
}

@fragment
fn main(@location(0) param: vec2<f32>) -> @location(0) vec4<f32> {
    global_25 = param;
    function_();
    let _e3 = global_28;
    return _e3;
}
