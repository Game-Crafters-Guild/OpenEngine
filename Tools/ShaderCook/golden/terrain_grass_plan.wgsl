struct type_9 {
    member: array<vec4<f32>, 6>,
    member_1: vec4<f32>,
    member_2: vec4<i32>,
    member_3: vec4<f32>,
    member_4: vec4<f32>,
    member_5: vec4<f32>,
    member_6: vec4<f32>,
    member_7: vec4<f32>,
    member_8: vec4<i32>,
    member_9: vec2<f32>,
    member_10: f32,
    member_11: f32,
    member_12: u32,
}

struct type_20 {
    member: f32,
    member_1: f32,
    member_2: f32,
    member_3: f32,
    member_4: f32,
    member_5: f32,
    member_6: f32,
    member_7: f32,
    member_8: f32,
    member_9: u32,
    member_10: f32,
    member_11: u32,
    member_12: array<u32, 4>,
    member_13: f32,
    member_14: u32,
    member_15: u32,
    member_16: u32,
    member_17: u32,
    member_18: f32,
    member_19: f32,
    member_20: f32,
    member_21: f32,
    member_22: f32,
    member_23: f32,
    member_24: f32,
    member_25: u32,
    member_26: f32,
    member_27: f32,
    member_28: f32,
    member_29: f32,
    member_30: f32,
    member_31: u32,
    member_32: u32,
    member_33: u32,
    member_34: f32,
    member_35: f32,
    member_36: f32,
    member_37: f32,
    member_38: f32,
    member_39: f32,
    member_40: f32,
    member_41: u32,
    member_42: u32,
    member_43: u32,
    member_44: u32,
    member_45: u32,
    member_46: u32,
    member_47: u32,
    member_48: f32,
    member_49: f32,
    member_50: f32,
    member_51: f32,
    member_52: f32,
    member_53: f32,
    member_54: f32,
    member_55: f32,
    member_56: f32,
    member_57: f32,
    member_58: f32,
    member_59: f32,
    member_60: f32,
    member_61: f32,
    member_62: f32,
    member_63: f32,
    member_64: f32,
    member_65: f32,
    member_66: u32,
    member_67: u32,
    member_68: f32,
    member_69: f32,
    member_70: f32,
}

struct type_22 {
    member: array<type_20>,
}

struct type_26 {
    member: u32,
    member_1: u32,
    member_2: u32,
    member_3: u32,
}

struct type_28 {
    member: array<u32, 132>,
    member_1: array<type_26, 65025>,
}

struct type_35 {
    member: u32,
    member_1: u32,
    member_2: u32,
    member_3: i32,
    member_4: u32,
}

struct type_37 {
    member: array<type_35, 2>,
    member_1: u32,
    member_2: u32,
    member_3: u32,
    member_4: u32,
    member_5: u32,
    member_6: u32,
    member_7: u32,
    member_8: u32,
    member_9: u32,
}

@group(0) @binding(6)
var<uniform> global: type_9;
var<workgroup> global_1: array<u32, 129>;
var<workgroup> global_2: array<u32, 256>;
@group(0) @binding(0)
var<storage> global_3: type_22;
@group(0) @binding(1)
var<storage, read_write> global_4: type_28;
var<private> global_5: vec3<u32>;
@group(0) @binding(3)
var<storage, read_write> global_6: type_37;
var<workgroup> global_7: u32;
var<workgroup> global_8: atomic<u32>;
var<workgroup> global_9: f32;
var<workgroup> global_10: array<vec2<u32>, 256>;

fn function_() {
    var local: vec2<u32>;
    var phi_2656_: u32;
    var phi_2657_: u32;
    var phi_2658_: u32;
    var phi_2659_: f32;
    var phi_2660_: f32;
    var phi_2661_: f32;
    var phi_2664_: u32;
    var phi_2666_: u32;
    var phi_2665_: u32;
    var phi_2667_: u32;
    var phi_2741_: f32;
    var phi_2669_: f32;
    var phi_2668_: u32;
    var phi_2742_: f32;
    var phi_2743_: f32;
    var phi_2744_: f32;
    var phi_2747_: u32;
    var phi_2749_: u32;
    var phi_2748_: u32;
    var phi_2750_: u32;
    var local_1: f32;
    var phi_2671_: u32;
    var phi_2670_: u32;
    var phi_2697_: u32;
    var phi_2699_: u32;
    var phi_2701_: u32;
    var phi_2703_: f32;
    var phi_2706_: f32;
    var phi_2707_: f32;
    var phi_2710_: u32;
    var phi_2714_: u32;
    var phi_2713_: f32;
    var phi_2712_: u32;
    var phi_2715_: u32;
    var phi_2771_: u32;
    var local_2: u32;
    var phi_2672_: u32;
    var phi_2695_: vec2<u32>;
    var phi_2688_: u32;
    var phi_2682_: u32;
    var phi_2673_: u32;
    var phi_2674_: u32;
    var phi_2676_: u32;
    var phi_2678_: u32;
    var phi_2683_: u32;
    var phi_2775_: u32;
    var phi_2773_: u32;
    var phi_2774_: u32;
    var phi_2772_: u32;
    var local_3: f32;
    var local_4: f32;
    var local_5: u32;

    let _e60 = global_5[0u];
    let _e63 = global.member_2[2u];
    if (_e63 <= 0i) {
        phi_2656_ = 0u;
    } else {
        let _e65 = bitcast<u32>(_e63);
        phi_2656_ = min((_e65 * _e65), 65025u);
    }
    let _e69 = phi_2656_;
    let _e71 = global_6.member_5;
    let _e72 = (_e60 < 129u);
    phi_2657_ = 0u;
    if _e72 {
        let _e75 = global_4.member[_e60];
        global_1[_e60] = _e75;
        phi_2657_ = _e75;
    }
    let _e78 = phi_2657_;
    workgroupBarrier();
    global_2[_e60] = _e78;
    workgroupBarrier();
    phi_2658_ = 128u;
    loop {
        let _e81 = phi_2658_;
        if (_e81 > 0u) {
            if (_e60 < _e81) {
                let _e86 = global_2[(_e60 + _e81)];
                let _e87 = global_2[_e60];
                global_2[_e60] = (_e87 + _e86);
            }
            workgroupBarrier();
            continue;
        } else {
            break;
        }
        continuing {
            phi_2658_ = (_e81 >> bitcast<u32>(1u));
        }
    }
    let _e91 = (_e60 == 0u);
    if _e91 {
        let _e93 = global_2[0i];
        global_7 = _e93;
        atomicStore((&global_8), 0u);
    }
    workgroupBarrier();
    phi_2665_ = 0u;
    if _e72 {
        let _e95 = global_1[_e60];
        phi_2666_ = 0u;
        if (_e95 > 0u) {
            let _e99 = global.member_3[3u];
            let _e100 = (_e99 - 8f);
            let _e101 = f32(_e60);
            let _e102 = (_e101 * 8f);
            let _e105 = global.member_7[0u];
            let _e108 = global.member_7[1u];
            switch bitcast<i32>(0u) {
                default: {
                    if (_e100 <= 0f) {
                        phi_2659_ = 0f;
                        break;
                    }
                    phi_2659_ = (max(_e105, 0f) * pow(clamp((1f - (_e102 / _e100)), 0f, 1f), max(_e108, 0f)));
                    break;
                }
            }
            let _e119 = phi_2659_;
            let _e121 = min((_e119 * 64f), 16384f);
            let _e125 = global.member_1[1u];
            let _e128 = global.member_3[0u];
            let _e132 = global.member_4[3u];
            let _e135 = global.member_6[3u];
            let _e137 = ((_e132 * _e135) * 0.5f);
            let _e140 = global.member_9[0u];
            let _e143 = global.member_7[2u];
            let _e146 = global.member_7[3u];
            switch bitcast<i32>(0u) {
                default: {
                    if ((_e137 <= 0f) || (_e143 <= 0f)) {
                        phi_2661_ = 1f;
                        break;
                    }
                    let _e155 = ((1.5f * max(0f, (_e101 * 4f))) / _e137);
                    if (_e155 <= _e140) {
                        phi_2661_ = 1f;
                        break;
                    }
                    let _e161 = ((((_e121 * 0.015625f) * min(_e155, (_e143 * 6f))) * _e146) * _e102);
                    let _e163 = (3.912f * max(max((_e125 - _e128), 0f), 0f));
                    if (_e161 > _e163) {
                        phi_2660_ = (_e163 / _e161);
                    } else {
                        phi_2660_ = 1f;
                    }
                    let _e167 = phi_2660_;
                    phi_2661_ = _e167;
                    break;
                }
            }
            let _e169 = phi_2661_;
            let _e172 = global.member_9[1u];
            let _e177 = (_e121 * (_e169 + ((1f - _e172) * (1f - _e169))));
            switch bitcast<i32>(0u) {
                default: {
                    if (_e177 <= 0f) {
                        phi_2664_ = 0u;
                        break;
                    }
                    phi_2664_ = min(u32(ceil(_e177)), 16384u);
                    break;
                }
            }
            let _e184 = phi_2664_;
            phi_2666_ = (_e95 * _e184);
        }
        let _e187 = phi_2666_;
        phi_2665_ = _e187;
    }
    let _e189 = phi_2665_;
    global_2[_e60] = _e189;
    workgroupBarrier();
    phi_2667_ = 128u;
    loop {
        let _e191 = phi_2667_;
        if (_e191 > 0u) {
            if (_e60 < _e191) {
                let _e196 = global_2[(_e60 + _e191)];
                let _e197 = global_2[_e60];
                global_2[_e60] = (_e197 + _e196);
            }
            workgroupBarrier();
            continue;
        } else {
            break;
        }
        continuing {
            phi_2667_ = (_e191 >> bitcast<u32>(1u));
        }
    }
    let _e202 = global_2[0i];
    workgroupBarrier();
    phi_2741_ = 1f;
    phi_2669_ = 0f;
    phi_2668_ = 0u;
    loop {
        let _e204 = phi_2741_;
        let _e206 = phi_2669_;
        let _e208 = phi_2668_;
        local_1 = _e206;
        if (_e208 < 10u) {
            let _e211 = ((_e206 + _e204) * 0.5f);
            phi_2748_ = 0u;
            if _e72 {
                let _e213 = global_1[_e60];
                phi_2749_ = 0u;
                if (_e213 > 0u) {
                    let _e217 = global.member_3[3u];
                    let _e219 = ((_e217 - 8f) * _e211);
                    let _e220 = f32(_e60);
                    let _e221 = (_e220 * 8f);
                    let _e224 = global.member_7[0u];
                    let _e227 = global.member_7[1u];
                    switch bitcast<i32>(0u) {
                        default: {
                            if (_e219 <= 0f) {
                                phi_2742_ = 0f;
                                break;
                            }
                            phi_2742_ = (max(_e224, 0f) * pow(clamp((1f - (_e221 / _e219)), 0f, 1f), max(_e227, 0f)));
                            break;
                        }
                    }
                    let _e238 = phi_2742_;
                    let _e240 = min((_e238 * 64f), 16384f);
                    let _e244 = global.member_1[1u];
                    let _e247 = global.member_3[0u];
                    let _e251 = global.member_4[3u];
                    let _e254 = global.member_6[3u];
                    let _e256 = ((_e251 * _e254) * 0.5f);
                    let _e259 = global.member_9[0u];
                    let _e262 = global.member_7[2u];
                    let _e265 = global.member_7[3u];
                    switch bitcast<i32>(0u) {
                        default: {
                            if ((_e256 <= 0f) || (_e262 <= 0f)) {
                                phi_2744_ = 1f;
                                break;
                            }
                            let _e274 = ((1.5f * max(0f, (_e220 * 4f))) / _e256);
                            if (_e274 <= _e259) {
                                phi_2744_ = 1f;
                                break;
                            }
                            let _e280 = ((((_e240 * 0.015625f) * min(_e274, (_e262 * 6f))) * _e265) * _e221);
                            let _e282 = (3.912f * max(max((_e244 - _e247), 0f), 0f));
                            if (_e280 > _e282) {
                                phi_2743_ = (_e282 / _e280);
                            } else {
                                phi_2743_ = 1f;
                            }
                            let _e286 = phi_2743_;
                            phi_2744_ = _e286;
                            break;
                        }
                    }
                    let _e288 = phi_2744_;
                    let _e291 = global.member_9[1u];
                    let _e296 = (_e240 * (_e288 + ((1f - _e291) * (1f - _e288))));
                    switch bitcast<i32>(0u) {
                        default: {
                            if (_e296 <= 0f) {
                                phi_2747_ = 0u;
                                break;
                            }
                            phi_2747_ = min(u32(ceil(_e296)), 16384u);
                            break;
                        }
                    }
                    let _e303 = phi_2747_;
                    phi_2749_ = (_e213 * _e303);
                }
                let _e306 = phi_2749_;
                phi_2748_ = _e306;
            }
            let _e308 = phi_2748_;
            global_2[_e60] = _e308;
            workgroupBarrier();
            phi_2750_ = 128u;
            loop {
                let _e310 = phi_2750_;
                if (_e310 > 0u) {
                    if (_e60 < _e310) {
                        let _e315 = global_2[(_e60 + _e310)];
                        let _e316 = global_2[_e60];
                        global_2[_e60] = (_e316 + _e315);
                    }
                    workgroupBarrier();
                    continue;
                } else {
                    break;
                }
                continuing {
                    phi_2750_ = (_e310 >> bitcast<u32>(1u));
                }
            }
            let _e320 = global_2[0i];
            workgroupBarrier();
            let _e321 = (_e320 <= _e71);
            local_3 = select(_e211, _e204, _e321);
            local_4 = select(_e206, _e211, _e321);
            continue;
        } else {
            break;
        }
        continuing {
            let _e691 = local_3;
            phi_2741_ = _e691;
            let _e694 = local_4;
            phi_2669_ = _e694;
            phi_2668_ = (_e208 + bitcast<u32>(1i));
        }
    }
    if _e91 {
        let _e328 = local_1;
        global_9 = select(_e328, 1f, (_e202 <= _e71));
    }
    workgroupBarrier();
    let _e330 = global_9;
    let _e332 = ((_e69 + 255u) / 256u);
    let _e334 = min((_e60 * _e332), _e69);
    let _e336 = min((_e334 + _e332), _e69);
    local = vec2<u32>(0u, 0u);
    phi_2671_ = 0u;
    phi_2670_ = _e334;
    loop {
        let _e338 = phi_2671_;
        let _e340 = phi_2670_;
        local_2 = _e338;
        if (_e340 < _e336) {
            let _e342 = bitcast<u32>(_e63);
            let _e345 = global.member_4[2u];
            let _e348 = global.member_6[2u];
            let _e351 = (abs(_e345) > abs(_e348));
            let _e352 = (_e340 / _e342);
            let _e353 = (_e340 % _e342);
            let _e354 = select(_e353, _e352, _e351);
            let _e355 = select(_e352, _e353, _e351);
            if (_e345 < 0f) {
                phi_2697_ = ((_e342 - 1u) - _e354);
            } else {
                phi_2697_ = _e354;
            }
            let _e360 = phi_2697_;
            if (_e348 < 0f) {
                phi_2699_ = ((_e342 - 1u) - _e355);
            } else {
                phi_2699_ = _e355;
            }
            let _e365 = phi_2699_;
            let _e367 = global.member_12;
            if (_e367 != 0u) {
                phi_2701_ = ((_e365 * _e342) + _e360);
            } else {
                phi_2701_ = _e340;
            }
            let _e372 = phi_2701_;
            let _e376 = global_4.member_1[_e372].member_2;
            let _e377 = (_e376 & 1073741823u);
            phi_2714_ = 0u;
            phi_2713_ = 0f;
            phi_2712_ = 0u;
            if ((_e376 & 2147483648u) != 0u) {
                let _e385 = ((_e63 - 1i) / 2i);
                let _e388 = global.member_2[0u];
                let _e394 = global.member_2[1u];
                let _e400 = ((vec2<f32>(f32(((_e388 - _e385) + bitcast<i32>((_e372 % _e342)))), f32(((_e394 - _e385) + bitcast<i32>((_e372 / _e342))))) * 8f) + vec2<f32>(4f, 4f));
                let _e402 = global.member_1;
                let _e403 = _e402.xz;
                let _e404 = distance(_e400, _e403);
                let _e407 = global_3.member[_e377];
                let _e416 = ((_e407.member_17 & 4u) != 0u);
                let _e421 = global.member_1[3u];
                let _e423 = ((max(_e407.member_23, 0f) * _e421) * _e330);
                switch bitcast<i32>(0u) {
                    default: {
                        if (_e423 <= 0f) {
                            phi_2703_ = 0f;
                            break;
                        }
                        phi_2703_ = (max(select(_e407.member_18, _e407.member_50, _e416), 0f) * pow(clamp((1f - (_e404 / _e423)), 0f, 1f), max(_e407.member_22, 0f)));
                        break;
                    }
                }
                let _e434 = phi_2703_;
                let _e436 = min((_e434 * 64f), 16384f);
                let _e440 = global_4.member_1[_e372].member_1;
                let _e444 = global_4.member[129i];
                let _e448 = global.member_5[2u];
                let _e449 = (_e400 - _e403);
                let _e455 = select(_e407.member_20, 0f, _e416);
                let _e459 = global.member_4[3u];
                let _e462 = global.member_6[3u];
                let _e464 = ((_e459 * _e462) * 0.5f);
                let _e467 = global.member_1[1u];
                let _e469 = (_e467 - min(bitcast<f32>(_e440), bitcast<f32>(_e444)));
                switch bitcast<i32>(0u) {
                    default: {
                        if ((_e464 <= 0f) || (_e455 <= 0f)) {
                            phi_2707_ = 1f;
                            break;
                        }
                        let _e476 = max(_e469, 0f);
                        let _e484 = ((1.5f * max((((_e345 * _e449.x) + (_e348 * _e449.y)) - (_e448 * _e469)), (sqrt(((_e404 * _e404) + (_e476 * _e476))) * 0.5f))) / _e464);
                        if (_e484 <= _e455) {
                            phi_2707_ = 1f;
                            break;
                        }
                        let _e490 = ((((_e436 * 0.015625f) * min(_e484, (_e455 * 6f))) * _e407.member_19) * _e404);
                        let _e492 = (3.912f * max(_e476, 0f));
                        if (_e490 > _e492) {
                            phi_2706_ = (_e492 / _e490);
                        } else {
                            phi_2706_ = 1f;
                        }
                        let _e496 = phi_2706_;
                        phi_2707_ = _e496;
                        break;
                    }
                }
                let _e498 = phi_2707_;
                let _e501 = global.member_9[1u];
                let _e506 = (_e436 * (_e498 + ((1f - _e501) * (1f - _e498))));
                let _e509 = global.member_3[2u];
                switch bitcast<i32>(0u) {
                    default: {
                        if (_e506 <= 0f) {
                            phi_2710_ = 0u;
                            break;
                        }
                        phi_2710_ = min(u32(ceil(_e506)), 16384u);
                        break;
                    }
                }
                let _e518 = phi_2710_;
                phi_2714_ = select(1u, 0u, (_e404 < _e509));
                phi_2713_ = _e506;
                phi_2712_ = _e518;
            }
            let _e520 = phi_2714_;
            let _e522 = phi_2713_;
            let _e524 = phi_2712_;
            global_4.member_1[_e372].member = _e524;
            global_4.member_1[_e372].member_1 = bitcast<u32>(_e522);
            let _e532 = (_e524 > 0u);
            if _e532 {
                phi_2715_ = ((2147483648u | (_e520 << bitcast<u32>(30u))) | _e377);
            } else {
                phi_2715_ = 0u;
            }
            let _e538 = phi_2715_;
            global_4.member_1[_e372].member_2 = _e538;
            phi_2771_ = _e338;
            if _e532 {
                let _e540 = local[_e520];
                local[_e520] = (_e540 + _e524);
                phi_2771_ = (_e338 + bitcast<u32>(1i));
            }
            let _e545 = phi_2771_;
            local_5 = _e545;
            continue;
        } else {
            break;
        }
        continuing {
            let _e706 = local_5;
            phi_2671_ = _e706;
            phi_2670_ = (_e340 + bitcast<u32>(1i));
        }
    }
    let _e549 = local_2;
    let _e550 = atomicAdd((&global_8), _e549);
    let _e551 = local;
    global_10[_e60] = _e551;
    workgroupBarrier();
    phi_2672_ = 1u;
    loop {
        let _e554 = phi_2672_;
        if (_e554 < 256u) {
            if (_e60 >= _e554) {
                let _e559 = global_10[(_e60 - _e554)];
                phi_2695_ = _e559;
            } else {
                phi_2695_ = vec2<u32>(0u, 0u);
            }
            let _e561 = phi_2695_;
            workgroupBarrier();
            let _e562 = global_10[_e60];
            global_10[_e60] = (_e562 + _e561);
            workgroupBarrier();
            continue;
        } else {
            break;
        }
        continuing {
            phi_2672_ = (_e554 << bitcast<u32>(1u));
        }
    }
    let _e566 = global_10[_e60];
    let _e567 = local;
    let _e568 = (_e566 - _e567);
    let _e570 = global_10[255i];
    phi_2688_ = _e568.x;
    phi_2682_ = _e568.y;
    phi_2673_ = _e334;
    loop {
        let _e574 = phi_2688_;
        let _e576 = phi_2682_;
        let _e578 = phi_2673_;
        if (_e578 < _e336) {
            let _e580 = bitcast<u32>(_e63);
            let _e583 = global.member_4[2u];
            let _e586 = global.member_6[2u];
            let _e589 = (abs(_e583) > abs(_e586));
            let _e590 = (_e578 / _e580);
            let _e591 = (_e578 % _e580);
            let _e592 = select(_e591, _e590, _e589);
            let _e593 = select(_e590, _e591, _e589);
            if (_e583 < 0f) {
                phi_2674_ = ((_e580 - 1u) - _e592);
            } else {
                phi_2674_ = _e592;
            }
            let _e598 = phi_2674_;
            if (_e586 < 0f) {
                phi_2676_ = ((_e580 - 1u) - _e593);
            } else {
                phi_2676_ = _e593;
            }
            let _e603 = phi_2676_;
            let _e605 = global.member_12;
            let _e606 = (_e605 != 0u);
            if _e606 {
                phi_2678_ = ((_e603 * _e580) + _e598);
            } else {
                phi_2678_ = _e578;
            }
            let _e610 = phi_2678_;
            let _e614 = global_4.member_1[_e610].member;
            if (_e614 == 0u) {
                global_4.member_1[_e610].member_3 = 0u;
                phi_2774_ = _e574;
                phi_2772_ = _e576;
                continue;
            }
            let _e622 = global_4.member_1[_e610].member_2;
            if (((_e622 >> bitcast<u32>(30u)) & 1u) == 0u) {
                global_4.member_1[_e610].member_3 = _e574;
                phi_2775_ = (_e574 + _e614);
                phi_2773_ = _e576;
            } else {
                if _e606 {
                    phi_2683_ = ((_e570.y - _e576) - _e614);
                } else {
                    phi_2683_ = _e576;
                }
                let _e635 = phi_2683_;
                global_4.member_1[_e610].member_3 = _e635;
                phi_2775_ = _e574;
                phi_2773_ = (_e576 + _e614);
            }
            let _e641 = phi_2775_;
            let _e643 = phi_2773_;
            phi_2774_ = _e641;
            phi_2772_ = _e643;
            continue;
        } else {
            break;
        }
        continuing {
            let _e645 = phi_2774_;
            let _e647 = phi_2772_;
            phi_2688_ = _e645;
            phi_2682_ = _e647;
            phi_2673_ = (_e578 + bitcast<u32>(1i));
        }
    }
    if _e91 {
        global_6.member[0i].member_1 = _e570.x;
        global_6.member[0i].member_4 = 0u;
        global_6.member[1i].member_1 = _e570.y;
        global_6.member[1i].member_4 = (_e71 - _e570.y);
        let _e665 = (_e570.x + _e570.y);
        global_6.member_1 = _e665;
        global_6.member_7 = ((_e665 + 63u) / 64u);
        global_6.member_8 = 1u;
        global_6.member_9 = 1u;
        let _e672 = global_7;
        global_6.member_2 = _e672;
        let _e674 = atomicLoad((&global_8));
        global_6.member_6 = _e674;
        global_6.member_3 = 0u;
        global_6.member_4 = bitcast<u32>(_e330);
    }
    return;
}

@compute @workgroup_size(256, 1, 1)
fn main(@builtin(local_invocation_id) param: vec3<u32>) {
    global_5 = param;
    function_();
}
