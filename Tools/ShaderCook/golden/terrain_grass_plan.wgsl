struct type_15 {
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

struct type_23 {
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
    member_37: u32,
    member_38: u32,
    member_39: u32,
    member_40: u32,
    member_41: u32,
    member_42: u32,
    member_43: u32,
    member_44: f32,
    member_45: f32,
    member_46: f32,
    member_47: f32,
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
    member_62: u32,
    member_63: u32,
    member_64: f32,
    member_65: f32,
    member_66: f32,
    member_67: f32,
}

struct type_25 {
    member: array<type_23>,
}

struct type_29 {
    member: u32,
    member_1: u32,
    member_2: u32,
    member_3: u32,
}

struct type_31 {
    member: array<u32, 132>,
    member_1: array<type_29, 65025>,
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

var<private> global: vec3<u32>;
var<workgroup> global_1: array<u32, 256>;
@group(0) @binding(6)
var<uniform> global_2: type_15;
var<workgroup> global_3: array<u32, 129>;
@group(0) @binding(0)
var<storage> global_4: type_25;
@group(0) @binding(1)
var<storage, read_write> global_5: type_31;
@group(0) @binding(3)
var<storage, read_write> global_6: type_37;
var<workgroup> global_7: u32;
var<workgroup> global_8: atomic<u32>;
var<workgroup> global_9: f32;
var<workgroup> global_10: array<vec2<u32>, 256>;

fn function_() {
    var local: vec2<u32>;
    var phi_2785_: u32;
    var phi_2786_: u32;
    var phi_2787_: u32;
    var phi_2788_: f32;
    var phi_2789_: f32;
    var phi_2790_: f32;
    var phi_2793_: u32;
    var phi_2795_: u32;
    var phi_2794_: u32;
    var phi_2796_: u32;
    var phi_2870_: f32;
    var phi_2798_: f32;
    var phi_2797_: u32;
    var phi_2871_: f32;
    var phi_2872_: f32;
    var phi_2873_: f32;
    var phi_2876_: u32;
    var phi_2878_: u32;
    var phi_2877_: u32;
    var phi_2879_: u32;
    var local_1: f32;
    var phi_2800_: u32;
    var phi_2799_: u32;
    var phi_2826_: u32;
    var phi_2828_: u32;
    var phi_2830_: u32;
    var phi_2832_: f32;
    var phi_2835_: f32;
    var phi_2836_: f32;
    var phi_2839_: u32;
    var phi_2843_: u32;
    var phi_2842_: f32;
    var phi_2841_: u32;
    var phi_2844_: u32;
    var phi_2900_: u32;
    var local_2: u32;
    var phi_2801_: u32;
    var phi_2824_: vec2<u32>;
    var phi_2817_: u32;
    var phi_2811_: u32;
    var phi_2802_: u32;
    var phi_2803_: u32;
    var phi_2805_: u32;
    var phi_2807_: u32;
    var phi_2812_: u32;
    var phi_2904_: u32;
    var phi_2902_: u32;
    var phi_2903_: u32;
    var phi_2901_: u32;
    var local_3: f32;
    var local_4: f32;
    var local_5: u32;

    let _e60 = global[0u];
    let _e63 = global_2.member_2[2u];
    if (_e63 <= 0i) {
        phi_2785_ = 0u;
    } else {
        let _e65 = bitcast<u32>(_e63);
        phi_2785_ = min((_e65 * _e65), 65025u);
    }
    let _e69 = phi_2785_;
    let _e71 = global_6.member_5;
    let _e72 = (_e60 < 129u);
    phi_2786_ = 0u;
    if _e72 {
        let _e75 = global_5.member[_e60];
        global_3[_e60] = _e75;
        phi_2786_ = _e75;
    }
    let _e78 = phi_2786_;
    global_1[_e60] = _e78;
    phi_2787_ = 64u;
    loop {
        let _e81 = phi_2787_;
        if (_e81 > 0u) {
            workgroupBarrier();
            if (_e60 < _e81) {
                let _e84 = global_1[_e60];
                let _e87 = global_1[(_e60 + _e81)];
                let _e92 = global_1[(_e60 + (_e81 * 2u))];
                let _e96 = global_1[(_e60 + (_e81 * 3u))];
                global_1[_e60] = ((_e84 + _e87) + (_e92 + _e96));
            }
            continue;
        } else {
            break;
        }
        continuing {
            phi_2787_ = (_e81 / 4u);
        }
    }
    workgroupBarrier();
    let _e101 = global_1[0i];
    workgroupBarrier();
    let _e102 = (_e60 == 0u);
    if _e102 {
        global_7 = _e101;
        atomicStore((&global_8), 0u);
    }
    workgroupBarrier();
    phi_2794_ = 0u;
    if (true && _e72) {
        let _e105 = global_3[_e60];
        phi_2795_ = 0u;
        if (_e105 > 0u) {
            let _e109 = global_2.member_3[3u];
            let _e110 = (_e109 - 8f);
            let _e111 = f32(_e60);
            let _e112 = (_e111 * 8f);
            let _e115 = global_2.member_7[0u];
            let _e118 = global_2.member_7[1u];
            switch bitcast<i32>(0u) {
                default: {
                    if (_e110 <= 0f) {
                        phi_2788_ = 0f;
                        break;
                    }
                    phi_2788_ = (max(_e115, 0f) * pow(clamp((1f - (_e112 / _e110)), 0f, 1f), max(_e118, 0f)));
                    break;
                }
            }
            let _e129 = phi_2788_;
            let _e131 = min((_e129 * 64f), 16384f);
            let _e135 = global_2.member_1[1u];
            let _e138 = global_2.member_3[0u];
            let _e142 = global_2.member_4[3u];
            let _e145 = global_2.member_6[3u];
            let _e147 = ((_e142 * _e145) * 0.5f);
            let _e150 = global_2.member_9[0u];
            let _e153 = global_2.member_7[2u];
            let _e156 = global_2.member_7[3u];
            switch bitcast<i32>(0u) {
                default: {
                    if ((_e147 <= 0f) || (_e153 <= 0f)) {
                        phi_2790_ = 1f;
                        break;
                    }
                    let _e165 = ((1.5f * max(0f, (_e111 * 4f))) / _e147);
                    if (_e165 <= _e150) {
                        phi_2790_ = 1f;
                        break;
                    }
                    let _e171 = ((((_e131 * 0.015625f) * min(_e165, (_e153 * 6f))) * _e156) * _e112);
                    let _e173 = (3.912f * max(max((_e135 - _e138), 0f), 0f));
                    if (_e171 > _e173) {
                        phi_2789_ = (_e173 / _e171);
                    } else {
                        phi_2789_ = 1f;
                    }
                    let _e177 = phi_2789_;
                    phi_2790_ = _e177;
                    break;
                }
            }
            let _e179 = phi_2790_;
            let _e182 = global_2.member_9[1u];
            let _e187 = (_e131 * (_e179 + ((1f - _e182) * (1f - _e179))));
            switch bitcast<i32>(0u) {
                default: {
                    if (_e187 <= 0f) {
                        phi_2793_ = 0u;
                        break;
                    }
                    phi_2793_ = min(u32(ceil(_e187)), 16384u);
                    break;
                }
            }
            let _e194 = phi_2793_;
            phi_2795_ = (_e105 * _e194);
        }
        let _e197 = phi_2795_;
        phi_2794_ = _e197;
    }
    let _e199 = phi_2794_;
    global_1[_e60] = _e199;
    phi_2796_ = 64u;
    loop {
        let _e201 = phi_2796_;
        if (_e201 > 0u) {
            workgroupBarrier();
            if (_e60 < _e201) {
                let _e204 = global_1[_e60];
                let _e207 = global_1[(_e60 + _e201)];
                let _e212 = global_1[(_e60 + (_e201 * 2u))];
                let _e216 = global_1[(_e60 + (_e201 * 3u))];
                global_1[_e60] = ((_e204 + _e207) + (_e212 + _e216));
            }
            continue;
        } else {
            break;
        }
        continuing {
            phi_2796_ = (_e201 / 4u);
        }
    }
    workgroupBarrier();
    let _e220 = global_1[0i];
    workgroupBarrier();
    phi_2870_ = 1f;
    phi_2798_ = 0f;
    phi_2797_ = 0u;
    loop {
        let _e223 = phi_2870_;
        let _e225 = phi_2798_;
        let _e227 = phi_2797_;
        local_1 = _e225;
        if (_e227 < 10u) {
            let _e230 = ((_e225 + _e223) * 0.5f);
            phi_2877_ = 0u;
            if ((_e220 > _e71) && _e72) {
                let _e233 = global_3[_e60];
                phi_2878_ = 0u;
                if (_e233 > 0u) {
                    let _e237 = global_2.member_3[3u];
                    let _e239 = ((_e237 - 8f) * _e230);
                    let _e240 = f32(_e60);
                    let _e241 = (_e240 * 8f);
                    let _e244 = global_2.member_7[0u];
                    let _e247 = global_2.member_7[1u];
                    switch bitcast<i32>(0u) {
                        default: {
                            if (_e239 <= 0f) {
                                phi_2871_ = 0f;
                                break;
                            }
                            phi_2871_ = (max(_e244, 0f) * pow(clamp((1f - (_e241 / _e239)), 0f, 1f), max(_e247, 0f)));
                            break;
                        }
                    }
                    let _e258 = phi_2871_;
                    let _e260 = min((_e258 * 64f), 16384f);
                    let _e264 = global_2.member_1[1u];
                    let _e267 = global_2.member_3[0u];
                    let _e271 = global_2.member_4[3u];
                    let _e274 = global_2.member_6[3u];
                    let _e276 = ((_e271 * _e274) * 0.5f);
                    let _e279 = global_2.member_9[0u];
                    let _e282 = global_2.member_7[2u];
                    let _e285 = global_2.member_7[3u];
                    switch bitcast<i32>(0u) {
                        default: {
                            if ((_e276 <= 0f) || (_e282 <= 0f)) {
                                phi_2873_ = 1f;
                                break;
                            }
                            let _e294 = ((1.5f * max(0f, (_e240 * 4f))) / _e276);
                            if (_e294 <= _e279) {
                                phi_2873_ = 1f;
                                break;
                            }
                            let _e300 = ((((_e260 * 0.015625f) * min(_e294, (_e282 * 6f))) * _e285) * _e241);
                            let _e302 = (3.912f * max(max((_e264 - _e267), 0f), 0f));
                            if (_e300 > _e302) {
                                phi_2872_ = (_e302 / _e300);
                            } else {
                                phi_2872_ = 1f;
                            }
                            let _e306 = phi_2872_;
                            phi_2873_ = _e306;
                            break;
                        }
                    }
                    let _e308 = phi_2873_;
                    let _e311 = global_2.member_9[1u];
                    let _e316 = (_e260 * (_e308 + ((1f - _e311) * (1f - _e308))));
                    switch bitcast<i32>(0u) {
                        default: {
                            if (_e316 <= 0f) {
                                phi_2876_ = 0u;
                                break;
                            }
                            phi_2876_ = min(u32(ceil(_e316)), 16384u);
                            break;
                        }
                    }
                    let _e323 = phi_2876_;
                    phi_2878_ = (_e233 * _e323);
                }
                let _e326 = phi_2878_;
                phi_2877_ = _e326;
            }
            let _e328 = phi_2877_;
            global_1[_e60] = _e328;
            phi_2879_ = 64u;
            loop {
                let _e330 = phi_2879_;
                if (_e330 > 0u) {
                    workgroupBarrier();
                    if (_e60 < _e330) {
                        let _e333 = global_1[_e60];
                        let _e336 = global_1[(_e60 + _e330)];
                        let _e341 = global_1[(_e60 + (_e330 * 2u))];
                        let _e345 = global_1[(_e60 + (_e330 * 3u))];
                        global_1[_e60] = ((_e333 + _e336) + (_e341 + _e345));
                    }
                    continue;
                } else {
                    break;
                }
                continuing {
                    phi_2879_ = (_e330 / 4u);
                }
            }
            workgroupBarrier();
            let _e349 = global_1[0i];
            workgroupBarrier();
            let _e350 = (_e349 <= _e71);
            local_3 = select(_e230, _e223, _e350);
            local_4 = select(_e225, _e230, _e350);
            continue;
        } else {
            break;
        }
        continuing {
            let _e720 = local_3;
            phi_2870_ = _e720;
            let _e723 = local_4;
            phi_2798_ = _e723;
            phi_2797_ = (_e227 + bitcast<u32>(1i));
        }
    }
    if _e102 {
        let _e357 = local_1;
        global_9 = select(_e357, 1f, (_e220 <= _e71));
    }
    workgroupBarrier();
    let _e359 = global_9;
    let _e361 = ((_e69 + 255u) / 256u);
    let _e363 = min((_e60 * _e361), _e69);
    let _e365 = min((_e363 + _e361), _e69);
    local = vec2<u32>(0u, 0u);
    phi_2800_ = 0u;
    phi_2799_ = _e363;
    loop {
        let _e367 = phi_2800_;
        let _e369 = phi_2799_;
        local_2 = _e367;
        if (_e369 < _e365) {
            let _e371 = bitcast<u32>(_e63);
            let _e374 = global_2.member_4[2u];
            let _e377 = global_2.member_6[2u];
            let _e380 = (abs(_e374) > abs(_e377));
            let _e381 = (_e369 / _e371);
            let _e382 = (_e369 % _e371);
            let _e383 = select(_e382, _e381, _e380);
            let _e384 = select(_e381, _e382, _e380);
            if (_e374 < 0f) {
                phi_2826_ = ((_e371 - 1u) - _e383);
            } else {
                phi_2826_ = _e383;
            }
            let _e389 = phi_2826_;
            if (_e377 < 0f) {
                phi_2828_ = ((_e371 - 1u) - _e384);
            } else {
                phi_2828_ = _e384;
            }
            let _e394 = phi_2828_;
            let _e396 = global_2.member_12;
            if (_e396 != 0u) {
                phi_2830_ = ((_e394 * _e371) + _e389);
            } else {
                phi_2830_ = _e369;
            }
            let _e401 = phi_2830_;
            let _e405 = global_5.member_1[_e401].member_2;
            let _e406 = (_e405 & 1073741823u);
            phi_2843_ = 0u;
            phi_2842_ = 0f;
            phi_2841_ = 0u;
            if ((_e405 & 2147483648u) != 0u) {
                let _e414 = ((_e63 - 1i) / 2i);
                let _e417 = global_2.member_2[0u];
                let _e423 = global_2.member_2[1u];
                let _e429 = ((vec2<f32>(f32(((_e417 - _e414) + bitcast<i32>((_e401 % _e371)))), f32(((_e423 - _e414) + bitcast<i32>((_e401 / _e371))))) * 8f) + vec2<f32>(4f, 4f));
                let _e431 = global_2.member_1;
                let _e432 = _e431.xz;
                let _e433 = distance(_e429, _e432);
                let _e436 = global_4.member[_e406];
                let _e445 = ((_e436.member_17 & 4u) != 0u);
                let _e450 = global_2.member_1[3u];
                let _e452 = ((max(_e436.member_23, 0f) * _e450) * _e359);
                switch bitcast<i32>(0u) {
                    default: {
                        if (_e452 <= 0f) {
                            phi_2832_ = 0f;
                            break;
                        }
                        phi_2832_ = (max(select(_e436.member_18, _e436.member_46, _e445), 0f) * pow(clamp((1f - (_e433 / _e452)), 0f, 1f), max(_e436.member_22, 0f)));
                        break;
                    }
                }
                let _e463 = phi_2832_;
                let _e465 = min((_e463 * 64f), 16384f);
                let _e469 = global_5.member_1[_e401].member_1;
                let _e473 = global_5.member[129i];
                let _e477 = global_2.member_5[2u];
                let _e478 = (_e429 - _e432);
                let _e484 = select(_e436.member_20, 0f, _e445);
                let _e488 = global_2.member_4[3u];
                let _e491 = global_2.member_6[3u];
                let _e493 = ((_e488 * _e491) * 0.5f);
                let _e496 = global_2.member_1[1u];
                let _e498 = (_e496 - min(bitcast<f32>(_e469), bitcast<f32>(_e473)));
                switch bitcast<i32>(0u) {
                    default: {
                        if ((_e493 <= 0f) || (_e484 <= 0f)) {
                            phi_2836_ = 1f;
                            break;
                        }
                        let _e505 = max(_e498, 0f);
                        let _e513 = ((1.5f * max((((_e374 * _e478.x) + (_e377 * _e478.y)) - (_e477 * _e498)), (sqrt(((_e433 * _e433) + (_e505 * _e505))) * 0.5f))) / _e493);
                        if (_e513 <= _e484) {
                            phi_2836_ = 1f;
                            break;
                        }
                        let _e519 = ((((_e465 * 0.015625f) * min(_e513, (_e484 * 6f))) * _e436.member_19) * _e433);
                        let _e521 = (3.912f * max(_e505, 0f));
                        if (_e519 > _e521) {
                            phi_2835_ = (_e521 / _e519);
                        } else {
                            phi_2835_ = 1f;
                        }
                        let _e525 = phi_2835_;
                        phi_2836_ = _e525;
                        break;
                    }
                }
                let _e527 = phi_2836_;
                let _e530 = global_2.member_9[1u];
                let _e535 = (_e465 * (_e527 + ((1f - _e530) * (1f - _e527))));
                let _e538 = global_2.member_3[2u];
                switch bitcast<i32>(0u) {
                    default: {
                        if (_e535 <= 0f) {
                            phi_2839_ = 0u;
                            break;
                        }
                        phi_2839_ = min(u32(ceil(_e535)), 16384u);
                        break;
                    }
                }
                let _e547 = phi_2839_;
                phi_2843_ = select(1u, 0u, (_e433 < _e538));
                phi_2842_ = _e535;
                phi_2841_ = _e547;
            }
            let _e549 = phi_2843_;
            let _e551 = phi_2842_;
            let _e553 = phi_2841_;
            global_5.member_1[_e401].member = _e553;
            global_5.member_1[_e401].member_1 = bitcast<u32>(_e551);
            let _e561 = (_e553 > 0u);
            if _e561 {
                phi_2844_ = ((2147483648u | (_e549 << bitcast<u32>(30u))) | _e406);
            } else {
                phi_2844_ = 0u;
            }
            let _e567 = phi_2844_;
            global_5.member_1[_e401].member_2 = _e567;
            phi_2900_ = _e367;
            if _e561 {
                let _e569 = local[_e549];
                local[_e549] = (_e569 + _e553);
                phi_2900_ = (_e367 + bitcast<u32>(1i));
            }
            let _e574 = phi_2900_;
            local_5 = _e574;
            continue;
        } else {
            break;
        }
        continuing {
            let _e735 = local_5;
            phi_2800_ = _e735;
            phi_2799_ = (_e369 + bitcast<u32>(1i));
        }
    }
    let _e578 = local_2;
    let _e579 = atomicAdd((&global_8), _e578);
    let _e580 = local;
    global_10[_e60] = _e580;
    workgroupBarrier();
    phi_2801_ = 1u;
    loop {
        let _e583 = phi_2801_;
        if (_e583 < 256u) {
            if (_e60 >= _e583) {
                let _e588 = global_10[(_e60 - _e583)];
                phi_2824_ = _e588;
            } else {
                phi_2824_ = vec2<u32>(0u, 0u);
            }
            let _e590 = phi_2824_;
            workgroupBarrier();
            let _e591 = global_10[_e60];
            global_10[_e60] = (_e591 + _e590);
            workgroupBarrier();
            continue;
        } else {
            break;
        }
        continuing {
            phi_2801_ = (_e583 << bitcast<u32>(1u));
        }
    }
    let _e595 = global_10[_e60];
    let _e596 = local;
    let _e597 = (_e595 - _e596);
    let _e599 = global_10[255i];
    phi_2817_ = _e597.x;
    phi_2811_ = _e597.y;
    phi_2802_ = _e363;
    loop {
        let _e603 = phi_2817_;
        let _e605 = phi_2811_;
        let _e607 = phi_2802_;
        if (_e607 < _e365) {
            let _e609 = bitcast<u32>(_e63);
            let _e612 = global_2.member_4[2u];
            let _e615 = global_2.member_6[2u];
            let _e618 = (abs(_e612) > abs(_e615));
            let _e619 = (_e607 / _e609);
            let _e620 = (_e607 % _e609);
            let _e621 = select(_e620, _e619, _e618);
            let _e622 = select(_e619, _e620, _e618);
            if (_e612 < 0f) {
                phi_2803_ = ((_e609 - 1u) - _e621);
            } else {
                phi_2803_ = _e621;
            }
            let _e627 = phi_2803_;
            if (_e615 < 0f) {
                phi_2805_ = ((_e609 - 1u) - _e622);
            } else {
                phi_2805_ = _e622;
            }
            let _e632 = phi_2805_;
            let _e634 = global_2.member_12;
            let _e635 = (_e634 != 0u);
            if _e635 {
                phi_2807_ = ((_e632 * _e609) + _e627);
            } else {
                phi_2807_ = _e607;
            }
            let _e639 = phi_2807_;
            let _e643 = global_5.member_1[_e639].member;
            if (_e643 == 0u) {
                global_5.member_1[_e639].member_3 = 0u;
                phi_2903_ = _e603;
                phi_2901_ = _e605;
                continue;
            }
            let _e651 = global_5.member_1[_e639].member_2;
            if (((_e651 >> bitcast<u32>(30u)) & 1u) == 0u) {
                global_5.member_1[_e639].member_3 = _e603;
                phi_2904_ = (_e603 + _e643);
                phi_2902_ = _e605;
            } else {
                if _e635 {
                    phi_2812_ = ((_e599.y - _e605) - _e643);
                } else {
                    phi_2812_ = _e605;
                }
                let _e664 = phi_2812_;
                global_5.member_1[_e639].member_3 = _e664;
                phi_2904_ = _e603;
                phi_2902_ = (_e605 + _e643);
            }
            let _e670 = phi_2904_;
            let _e672 = phi_2902_;
            phi_2903_ = _e670;
            phi_2901_ = _e672;
            continue;
        } else {
            break;
        }
        continuing {
            let _e674 = phi_2903_;
            let _e676 = phi_2901_;
            phi_2817_ = _e674;
            phi_2811_ = _e676;
            phi_2802_ = (_e607 + bitcast<u32>(1i));
        }
    }
    if _e102 {
        global_6.member[0i].member_1 = _e599.x;
        global_6.member[0i].member_4 = 0u;
        global_6.member[1i].member_1 = _e599.y;
        global_6.member[1i].member_4 = (_e71 - _e599.y);
        let _e694 = (_e599.x + _e599.y);
        global_6.member_1 = _e694;
        global_6.member_7 = ((_e694 + 63u) / 64u);
        global_6.member_8 = 1u;
        global_6.member_9 = 1u;
        let _e701 = global_7;
        global_6.member_2 = _e701;
        let _e703 = atomicLoad((&global_8));
        global_6.member_6 = _e703;
        global_6.member_3 = 0u;
        global_6.member_4 = bitcast<u32>(_e359);
    }
    return;
}

@compute @workgroup_size(256, 1, 1)
fn main(@builtin(local_invocation_id) param: vec3<u32>) {
    global = param;
    function_();
}
