struct type_11 {
    member: f32,
    member_1: u32,
    member_2: f32,
    member_3: f32,
}

struct type_14 {
    member: vec3<f32>,
    member_1: f32,
    member_2: vec3<f32>,
    member_3: f32,
    member_4: vec3<f32>,
    member_5: f32,
    member_6: vec3<f32>,
    member_7: f32,
    member_8: vec3<f32>,
    member_9: f32,
    member_10: vec3<f32>,
    member_11: f32,
    member_12: f32,
    member_13: f32,
    member_14: f32,
    member_15: f32,
    member_16: vec3<f32>,
    member_17: f32,
    member_18: f32,
    member_19: f32,
    member_20: f32,
    member_21: f32,
    member_22: vec2<f32>,
    member_23: f32,
    member_24: f32,
    member_25: vec4<f32>,
    member_26: vec4<f32>,
    member_27: vec4<f32>,
    member_28: vec4<f32>,
    member_29: vec4<f32>,
    member_30: vec4<f32>,
    member_31: vec4<f32>,
    member_32: vec3<f32>,
    member_33: f32,
}

struct type_18 {
    member: f32,
    member_1: f32,
    member_2: f32,
    member_3: f32,
    member_4: vec3<f32>,
    member_5: f32,
    member_6: vec3<f32>,
    member_7: f32,
    member_8: vec3<f32>,
    member_9: f32,
    member_10: vec3<f32>,
    member_11: vec3<f32>,
    member_12: vec3<f32>,
    member_13: vec3<f32>,
    member_14: f32,
    member_15: f32,
    member_16: f32,
    member_17: f32,
    member_18: f32,
    member_19: vec2<f32>,
    member_20: f32,
    member_21: f32,
    member_22: f32,
    member_23: vec3<f32>,
    member_24: u32,
    member_25: f32,
    member_26: vec3<f32>,
    member_27: f32,
    member_28: vec3<f32>,
    member_29: f32,
    member_30: vec3<f32>,
    member_31: f32,
}

@group(0) @binding(5)
var<storage> global: type_11;
@group(0) @binding(0)
var<uniform> global_1: type_14;
@group(0) @binding(65)
var global_2: sampler;
@group(0) @binding(1)
var global_3: texture_2d<f32>;
@group(0) @binding(2)
var<uniform> global_4: type_18;
@group(0) @binding(67)
var global_5: sampler;
@group(0) @binding(3)
var global_6: texture_2d<f32>;
var<private> global_7: vec4<f32>;
@group(0) @binding(68)
var global_8: sampler;
@group(0) @binding(4)
var global_9: texture_2d<f32>;
var<private> global_10: vec2<f32>;

fn function_() {
    var phi_6440_: vec3<f32>;
    var phi_6394_: vec3<f32>;
    var phi_6395_: vec3<f32>;
    var phi_6396_: vec3<f32>;
    var phi_6400_: vec3<f32>;
    var phi_6398_: f32;
    var phi_6401_: vec3<f32>;
    var phi_6402_: vec3<f32>;
    var local: bool;
    var local_1: f32;
    var phi_6411_: vec3<f32>;
    var phi_6409_: f32;
    var phi_6412_: vec3<f32>;
    var phi_6413_: vec3<f32>;
    var local_2: bool;
    var local_3: f32;
    var phi_6417_: vec3<f32>;
    var phi_6415_: f32;
    var phi_6418_: vec3<f32>;
    var phi_6419_: vec3<f32>;
    var phi_6420_: vec3<f32>;
    var phi_3050_: bool;
    var phi_6421_: vec2<f32>;
    var phi_6426_: f32;
    var phi_6422_: f32;
    var phi_6436_: vec3<f32>;
    var phi_6428_: vec2<f32>;
    var phi_6427_: vec2<f32>;
    var phi_6429_: f32;
    var phi_6430_: f32;
    var phi_6431_: f32;
    var phi_6439_: vec3<f32>;
    var phi_6438_: vec3<f32>;
    var phi_6297_: f32;
    var phi_4924_: bool;
    var phi_6292_: f32;
    var phi_4947_: bool;
    var phi_6294_: f32;
    var phi_6295_: vec3<f32>;
    var phi_6302_: f32;
    var phi_6303_: f32;
    var phi_6304_: f32;
    var phi_6381_: vec3<f32>;
    var phi_6306_: f32;
    var phi_6380_: vec3<f32>;
    var phi_6305_: f32;
    var phi_6308_: vec3<f32>;
    var phi_6307_: i32;
    var local_4: vec3<f32>;
    var phi_6322_: vec3<f32>;
    var phi_6325_: vec3<f32>;
    var phi_6323_: f32;
    var phi_6326_: vec3<f32>;
    var phi_6328_: vec3<f32>;
    var phi_6327_: i32;
    var local_5: vec3<f32>;
    var phi_6352_: vec3<f32>;
    var phi_6331_: f32;
    var phi_6330_: bool;
    var phi_6367_: f32;
    var phi_6353_: vec3<f32>;
    var phi_5956_: bool;
    var phi_6357_: f32;
    var phi_5979_: bool;
    var phi_6359_: f32;
    var phi_6360_: vec3<f32>;
    var phi_6372_: vec3<f32>;
    var phi_6373_: vec3<f32>;
    var phi_6374_: vec3<f32>;

    switch bitcast<i32>(0u) {
        default: {
            let _e144 = global_10;
            let _e147 = ((_e144.x * 2f) - 1f);
            let _e151 = (((1f - _e144.y) * 2f) - 1f);
            let _e153 = global_1.member_21;
            let _e155 = global_1.member_20;
            let _e156 = max(_e155, 0.001f);
            if (_e153 <= 0f) {
                switch bitcast<i32>(0u) {
                    default: {
                        let _e160 = global_1.member_23;
                        let _e161 = clamp(_e160, 0f, 1f);
                        let _e163 = global_1.member_7;
                        let _e165 = (_e151 - clamp(_e163, -1f, 1f));
                        let _e168 = clamp(((1f - _e165) * 0.5f), 0f, 1f);
                        let _e171 = global_1.member_28[3u];
                        if (_e171 >= 0.5f) {
                            if (_e168 < 0.5f) {
                                let _e175 = global_1.member_28;
                                let _e178 = global_1.member_29;
                                phi_6440_ = mix(_e175.xyz, _e178.xyz, vec3(smoothstep(0f, 0.5f, _e168)));
                            } else {
                                let _e184 = global_1.member_29;
                                let _e187 = global_1.member_30;
                                phi_6440_ = mix(_e184.xyz, _e187.xyz, vec3(smoothstep(0.5f, 1f, _e168)));
                            }
                            let _e193 = phi_6440_;
                            let _e195 = global_1.member_1;
                            let _e198 = global.member_2;
                            let _e202 = (_e193 * (exp2(_e195) * select(1f, _e198, (_e198 > 0f))));
                            global_7 = vec4<f32>(_e202.x, _e202.y, _e202.z, 1f);
                            break;
                        }
                        let _e208 = global_1.member_32;
                        let _e210 = global_1.member_6;
                        let _e213 = (_e210 - (_e208 * dot(_e210, _e208)));
                        phi_6394_ = _e213;
                        if (dot(_e213, _e213) < 0.000001f) {
                            let _e217 = global_1.member_4;
                            phi_6394_ = (_e217 - (_e208 * dot(_e217, _e208)));
                        }
                        let _e222 = phi_6394_;
                        phi_6395_ = _e222;
                        if (dot(_e222, _e222) < 0.000001f) {
                            let _e226 = global_1.member_2;
                            phi_6395_ = (_e226 - (_e208 * dot(_e226, _e208)));
                        }
                        let _e231 = phi_6395_;
                        phi_6396_ = _e231;
                        if (dot(_e231, _e231) < 0.000001f) {
                            let _e238 = select(vec3<f32>(1f, 0f, 0f), vec3<f32>(0f, 0f, 1f), vec3((abs(_e208.z) < 0.98f)));
                            phi_6396_ = (_e238 - (_e208 * dot(_e238, _e208)));
                        }
                        let _e243 = phi_6396_;
                        let _e244 = normalize(_e243);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e248 = global_1.member_26[1u];
                                let _e249 = (_e248 >= 0f);
                                local = _e249;
                                local_1 = _e248;
                                local_2 = _e249;
                                local_3 = _e248;
                                if _e249 {
                                    let _e252 = global_1.member_26[0u];
                                    let _e253 = sin(_e252);
                                    let _e254 = cos(_e252);
                                    let _e271 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e253 * _e208.x) + (_e254 * _e208.z)), ((_e254 * _e208.x) - (_e253 * _e208.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e208.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    phi_6402_ = (_e271.xyz * _e248);
                                    break;
                                }
                                let _e280 = normalize(cross(_e208, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e208.z) > 0.98f)))));
                                let _e284 = dot(_e208, _e208);
                                let _e294 = ((((asin(clamp(_e284, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e300 = (0.5f + ((0.5f * sign(_e294)) * sqrt(abs(_e294))));
                                let _e301 = vec2<f32>(((atan2(dot(_e208, normalize(cross(_e280, _e208))), dot(_e208, _e280)) * 0.15915494f) + 0.5f), _e300);
                                let _e306 = textureSampleLevel(global_3, global_2, vec2<f32>(_e301.x, clamp(_e300, 0.001953125f, 0.9980469f)), 0f);
                                let _e309 = global_4.member_24;
                                let _e310 = (_e309 == 2u);
                                let _e312 = global_4.member_8;
                                let _e314 = global_4.member_9;
                                let _e316 = global_4.member_10;
                                let _e318 = global_4.member_18;
                                let _e320 = global_4.member_23;
                                let _e322 = global_4.member_17;
                                let _e324 = global_4.member_13;
                                let _e327 = clamp(_e161, 0f, 1f);
                                let _e329 = mix((_e312 * max(_e314, 0f)), _e316, vec3(_e327));
                                phi_6400_ = _e306.xyz;
                                if (_e310 && (_e284 < 0f)) {
                                    phi_6400_ = mix(mix(_e329, _e320, vec3(clamp(_e318, 0f, 1f))), _e329, vec3(clamp((-(_e284) * max(_e322, 0.001f)), 0f, 1f)));
                                }
                                let _e342 = phi_6400_;
                                phi_6401_ = _e342;
                                if ((_e161 > 0f) && (_e284 > select(-1f, 0f, _e310))) {
                                    if _e310 {
                                        phi_6398_ = max(_e284, 0f);
                                    } else {
                                        phi_6398_ = abs(_e284);
                                    }
                                    let _e350 = phi_6398_;
                                    let _e358 = fract((((normalize(_e208) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e363 = (_e358 + vec3(dot(_e358, (_e358.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_6401_ = (_e342 + ((mix(_e324, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e350))) * (1f + ((fract(((_e363.x * _e363.y) * _e363.z)) - 0.5f) * 0.05f))) * _e327));
                                }
                                let _e377 = phi_6401_;
                                phi_6402_ = _e377;
                                break;
                            }
                        }
                        let _e379 = phi_6402_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e382 = local;
                                if _e382 {
                                    let _e385 = global_1.member_26[0u];
                                    let _e386 = sin(_e385);
                                    let _e387 = cos(_e385);
                                    let _e404 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e386 * _e244.x) + (_e387 * _e244.z)), ((_e387 * _e244.x) - (_e386 * _e244.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e244.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    let _e407 = local_1;
                                    phi_6413_ = (_e404.xyz * _e407);
                                    break;
                                }
                                let _e415 = normalize(cross(_e208, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e208.z) > 0.98f)))));
                                let _e419 = dot(_e244, _e208);
                                let _e429 = ((((asin(clamp(_e419, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e435 = (0.5f + ((0.5f * sign(_e429)) * sqrt(abs(_e429))));
                                let _e436 = vec2<f32>(((atan2(dot(_e244, normalize(cross(_e415, _e208))), dot(_e244, _e415)) * 0.15915494f) + 0.5f), _e435);
                                let _e441 = textureSampleLevel(global_3, global_2, vec2<f32>(_e436.x, clamp(_e435, 0.001953125f, 0.9980469f)), 0f);
                                let _e444 = global_4.member_24;
                                let _e445 = (_e444 == 2u);
                                let _e447 = global_4.member_8;
                                let _e449 = global_4.member_9;
                                let _e451 = global_4.member_10;
                                let _e453 = global_4.member_18;
                                let _e455 = global_4.member_23;
                                let _e457 = global_4.member_17;
                                let _e459 = global_4.member_13;
                                let _e462 = clamp(_e161, 0f, 1f);
                                let _e464 = mix((_e447 * max(_e449, 0f)), _e451, vec3(_e462));
                                phi_6411_ = _e441.xyz;
                                if (_e445 && (_e419 < 0f)) {
                                    phi_6411_ = mix(mix(_e464, _e455, vec3(clamp(_e453, 0f, 1f))), _e464, vec3(clamp((-(_e419) * max(_e457, 0.001f)), 0f, 1f)));
                                }
                                let _e477 = phi_6411_;
                                phi_6412_ = _e477;
                                if ((_e161 > 0f) && (_e419 > select(-1f, 0f, _e445))) {
                                    if _e445 {
                                        phi_6409_ = max(_e419, 0f);
                                    } else {
                                        phi_6409_ = abs(_e419);
                                    }
                                    let _e485 = phi_6409_;
                                    let _e493 = fract((((normalize(_e244) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e498 = (_e493 + vec3(dot(_e493, (_e493.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_6412_ = (_e477 + ((mix(_e459, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e485))) * (1f + ((fract(((_e498.x * _e498.y) * _e498.z)) - 0.5f) * 0.05f))) * _e462));
                                }
                                let _e512 = phi_6412_;
                                phi_6413_ = _e512;
                                break;
                            }
                        }
                        let _e514 = phi_6413_;
                        let _e515 = -(_e208);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e518 = local_2;
                                if _e518 {
                                    let _e521 = global_1.member_26[0u];
                                    let _e522 = sin(_e521);
                                    let _e523 = cos(_e521);
                                    let _e540 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e522 * _e515.x) + (_e523 * _e515.z)), ((_e523 * _e515.x) - (_e522 * _e515.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e515.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    let _e543 = local_3;
                                    phi_6419_ = (_e540.xyz * _e543);
                                    break;
                                }
                                let _e551 = normalize(cross(_e208, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e208.z) > 0.98f)))));
                                let _e555 = dot(_e515, _e208);
                                let _e565 = ((((asin(clamp(_e555, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e571 = (0.5f + ((0.5f * sign(_e565)) * sqrt(abs(_e565))));
                                let _e572 = vec2<f32>(((atan2(dot(_e515, normalize(cross(_e551, _e208))), dot(_e515, _e551)) * 0.15915494f) + 0.5f), _e571);
                                let _e577 = textureSampleLevel(global_3, global_2, vec2<f32>(_e572.x, clamp(_e571, 0.001953125f, 0.9980469f)), 0f);
                                let _e580 = global_4.member_24;
                                let _e581 = (_e580 == 2u);
                                let _e583 = global_4.member_8;
                                let _e585 = global_4.member_9;
                                let _e587 = global_4.member_10;
                                let _e589 = global_4.member_18;
                                let _e591 = global_4.member_23;
                                let _e593 = global_4.member_17;
                                let _e595 = global_4.member_13;
                                let _e598 = clamp(_e161, 0f, 1f);
                                let _e600 = mix((_e583 * max(_e585, 0f)), _e587, vec3(_e598));
                                phi_6417_ = _e577.xyz;
                                if (_e581 && (_e555 < 0f)) {
                                    phi_6417_ = mix(mix(_e600, _e591, vec3(clamp(_e589, 0f, 1f))), _e600, vec3(clamp((-(_e555) * max(_e593, 0.001f)), 0f, 1f)));
                                }
                                let _e613 = phi_6417_;
                                phi_6418_ = _e613;
                                if ((_e161 > 0f) && (_e555 > select(-1f, 0f, _e581))) {
                                    if _e581 {
                                        phi_6415_ = max(_e555, 0f);
                                    } else {
                                        phi_6415_ = abs(_e555);
                                    }
                                    let _e621 = phi_6415_;
                                    let _e629 = fract((((normalize(_e515) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e634 = (_e629 + vec3(dot(_e629, (_e629.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_6418_ = (_e613 + ((mix(_e595, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e621))) * (1f + ((fract(((_e634.x * _e634.y) * _e634.z)) - 0.5f) * 0.05f))) * _e598));
                                }
                                let _e648 = phi_6418_;
                                phi_6419_ = _e648;
                                break;
                            }
                        }
                        let _e650 = phi_6419_;
                        if (_e168 < 0.5f) {
                            phi_6420_ = mix(_e379, _e514, vec3(smoothstep(0f, 0.5f, _e168)));
                        } else {
                            phi_6420_ = mix(_e514, _e650, vec3(smoothstep(0.5f, 1f, _e168)));
                        }
                        let _e659 = phi_6420_;
                        let _e661 = global_4.member_15;
                        let _e663 = global_4.member_16;
                        let _e672 = mix(_e659, _e514, vec3(clamp((1f - smoothstep(0f, max((mix(_e661, _e663, _e161) * 3f), 0.015f), abs(_e165))), 0f, 1f)));
                        let _e674 = global_1.member_8;
                        let _e675 = normalize(_e674);
                        let _e677 = global_1.member_9;
                        let _e678 = (_e677 > 0f);
                        phi_3050_ = _e678;
                        if _e678 {
                            phi_3050_ = (_e675.y > -0.18f);
                        }
                        let _e682 = phi_3050_;
                        phi_6436_ = _e672;
                        if (_e682 && (_e161 < 0.98f)) {
                            let _e686 = global_1.member_2;
                            let _e687 = normalize(_e686);
                            let _e689 = global_1.member_4;
                            let _e690 = normalize(_e689);
                            let _e693 = global_1.member_3;
                            let _e697 = max(((_e677 * max(_e693, 0.1f)) * 16f), 0.055f);
                            let _e699 = global_1.member_13;
                            if (_e699 > 0.5f) {
                                let _e703 = vec2<f32>(dot(_e675, _e687), dot(_e675, _e690));
                                let _e704 = length(_e703);
                                phi_6421_ = _e703;
                                if (_e704 > 0.82f) {
                                    phi_6421_ = (_e703 * (0.82f / _e704));
                                }
                                let _e709 = phi_6421_;
                                let _e716 = vec2<f32>(((_e147 - (_e709.x / _e156)) * _e156), (_e165 - _e709.y));
                                let _e718 = -(dot(_e716, _e716));
                                let _e719 = (_e697 * _e697);
                                phi_6426_ = exp((_e718 / max(_e719, 0.000001f)));
                                phi_6422_ = exp((_e718 / max((_e719 * 26f), 0.000001f)));
                            } else {
                                let _e733 = vec2<f32>(((_e147 - (dot(_e675, _e687) / _e156)) * _e156), (_e165 - dot(_e675, _e690)));
                                let _e735 = smoothstep(-0.05f, 0.05f, dot(_e675, normalize(_e210)));
                                let _e737 = -(dot(_e733, _e733));
                                let _e738 = (_e697 * _e697);
                                phi_6426_ = (exp((_e737 / max(_e738, 0.000001f))) * _e735);
                                phi_6422_ = (exp((_e737 / max((_e738 * 26f), 0.000001f))) * _e735);
                            }
                            let _e749 = phi_6426_;
                            let _e751 = phi_6422_;
                            let _e753 = smoothstep(-0.05f, 0.05f, _e675.y);
                            let _e754 = smoothstep(-0.006f, 0.006f, _e165);
                            let _e755 = (1f - _e161);
                            let _e759 = global_1.member_16;
                            let _e763 = global_1.member_17;
                            phi_6436_ = ((_e672 + (((mix(_e759, vec3<f32>(1f, 0.48f, 0.18f), vec3((1f - smoothstep(0.04f, 0.55f, _e675.y)))) * ((clamp((_e763 * 0.018f), 0f, 1.2f) * _e753) * _e755)) * _e751) * _e754)) + (((_e759 * (((_e763 * 0.4f) * _e753) * _e755)) * _e749) * _e754));
                        }
                        let _e780 = phi_6436_;
                        let _e782 = global_1.member_10;
                        let _e783 = normalize(_e782);
                        let _e785 = smoothstep(-0.18f, 0.02f, _e783.y);
                        let _e787 = global_1.member_11;
                        phi_6438_ = _e780;
                        if ((_e787 > 0f) && (_e785 > 0f)) {
                            let _e792 = global_1.member_2;
                            let _e793 = normalize(_e792);
                            let _e795 = global_1.member_4;
                            let _e796 = normalize(_e795);
                            let _e799 = vec2<f32>(dot(_e783, _e793), dot(_e783, _e796));
                            let _e801 = global_1.member_13;
                            phi_6427_ = _e799;
                            if (_e801 > 0.5f) {
                                let _e803 = length(_e799);
                                phi_6428_ = _e799;
                                if (_e803 > 0.82f) {
                                    phi_6428_ = (_e799 * (0.82f / _e803));
                                }
                                let _e808 = phi_6428_;
                                phi_6427_ = _e808;
                            }
                            let _e810 = phi_6427_;
                            let _e815 = global_1.member_12;
                            let _e818 = global_1.member_5;
                            let _e821 = max(((_e815 * 6f) * max(_e818, 0.1f)), 0.05f);
                            let _e825 = vec2<f32>(((_e147 - (_e810.x / _e156)) * _e156), (_e165 - _e810.y));
                            let _e828 = smoothstep(-0.006f, 0.006f, _e165);
                            let _e829 = smoothstep(1f, 0.92f, (length(_e825) / _e821));
                            phi_6439_ = _e780;
                            if ((_e829 * _e828) > 0f) {
                                let _e835 = (((_e825 / vec2(_e821)) * 0.5f) + vec2<f32>(0.5f, 0.5f));
                                let _e840 = vec2<f32>(_e835.x, (1f - _e835.y));
                                let _e841 = textureSampleLevel(global_9, global_8, _e840, 0f);
                                let _e845 = dot(_e675, _e783);
                                let _e849 = global_1.member_19;
                                let _e852 = global_1.member_14;
                                let _e854 = global.member;
                                let _e858 = select(_e852, _e854, ((i32(_e849) != 0i) && (_e854 > 0f)));
                                let _e860 = select(1f, _e858, (_e858 > 0f));
                                let _e862 = global_1.member_15;
                                switch bitcast<i32>(0u) {
                                    default: {
                                        let _e866 = (((_e840 * 2f) - vec2<f32>(1f, 1f)) * vec2<f32>(1.1248595f, 1.1248595f));
                                        let _e867 = dot(_e866, _e866);
                                        if (_e867 > 1f) {
                                            phi_6429_ = 0f;
                                            break;
                                        }
                                        phi_6429_ = smoothstep(-0.04f, 0.04f, dot(vec3<f32>(_e866.x, _e866.y, sqrt(max(0f, (1f - _e867)))), normalize(vec3<f32>(dot(_e675, _e793), -(dot(_e675, _e796)), -(_e845)))));
                                        break;
                                    }
                                }
                                let _e879 = phi_6429_;
                                let _e887 = (_e787 / (0.000064439846f * max((0.5f * (1f - _e845)), 0.001f)));
                                let _e889 = ((_e887 * 0.00011f) * _e860);
                                switch bitcast<i32>(0u) {
                                    default: {
                                        if !((_e889 > 0.0225f)) {
                                            phi_6430_ = 1f;
                                            break;
                                        }
                                        phi_6430_ = ((0.0225f + (0.0225f * (1f - exp(((0.0225f - _e889) * 44.444443f))))) / _e889);
                                        break;
                                    }
                                }
                                let _e901 = phi_6430_;
                                let _e902 = (_e887 * _e860);
                                switch bitcast<i32>(0u) {
                                    default: {
                                        if !((_e902 > 0.36f)) {
                                            phi_6431_ = 1f;
                                            break;
                                        }
                                        phi_6431_ = ((0.36f + (0.36f * (1f - exp(((0.36f - _e902) * 2.7777777f))))) / _e902);
                                        break;
                                    }
                                }
                                let _e914 = phi_6431_;
                                phi_6439_ = (_e780 + (((((mix((vec3<f32>(0.937f, 1.008f, 1.109f) * ((0.000055f * (_e845 + 1f)) * _e901)), (vec3<f32>(1.2142f, 0.9614f, 0.7521f) * _e914), vec3(_e879)) * ((_e887 * (dot(_e841.xyz, vec3<f32>(0.2126f, 0.7152f, 0.0722f)) * 2.832059f)) * exp2(_e862))) * _e829) * _e841.w) * _e828) * _e785));
                            }
                            let _e933 = phi_6439_;
                            phi_6438_ = _e933;
                        }
                        let _e935 = phi_6438_;
                        let _e937 = global_1.member_1;
                        let _e940 = global.member_2;
                        let _e944 = (_e935 * (exp2(_e937) * select(1f, _e940, (_e940 > 0f))));
                        global_7 = vec4<f32>(_e944.x, _e944.y, _e944.z, 1f);
                        break;
                    }
                }
                break;
            }
            let _e950 = global_1.member_2;
            let _e953 = global_1.member_4;
            let _e956 = global_1.member_6;
            let _e962 = normalize(vec3<f32>(((_e147 * _e156) * _e153), (_e151 * _e153), -1f));
            let _e972 = normalize((((normalize(_e950) * _e962.x) + (normalize(_e953) * _e962.y)) + (normalize(_e956) * -(_e962.z))));
            let _e975 = global_1.member_28[3u];
            if (_e975 >= 0.5f) {
                let _e978 = max(_e972.y, 0f);
                let _e980 = max(-(_e972.y), 0f);
                let _e984 = global_1.member_28;
                let _e988 = global_1.member_29;
                let _e993 = global_1.member_30;
                let _e998 = global_1.member_1;
                let _e1001 = global.member_2;
                let _e1005 = ((((_e984.xyz * _e978) + (_e988.xyz * ((1f - _e978) - _e980))) + (_e993.xyz * _e980)) * (exp2(_e998) * select(1f, _e1001, (_e1001 > 0f))));
                global_7 = vec4<f32>(_e1005.x, _e1005.y, _e1005.z, 1f);
                break;
            }
            let _e1012 = global_1.member_26[1u];
            if (_e1012 >= 0f) {
                let _e1016 = global_1.member_26[0u];
                let _e1017 = sin(_e1016);
                let _e1018 = cos(_e1016);
                let _e1035 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e1017 * _e972.x) + (_e1018 * _e972.z)), ((_e1018 * _e972.x) - (_e1017 * _e972.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e972.y, -1f, 1f)) * 0.31830987f)), 0f);
                let _e1039 = global_1.member_1;
                let _e1042 = global.member_2;
                let _e1046 = ((_e1035.xyz * _e1012) * (exp2(_e1039) * select(1f, _e1042, (_e1042 > 0f))));
                global_7 = vec4<f32>(_e1046.x, _e1046.y, _e1046.z, 1f);
                break;
            }
            let _e1052 = global_4.member_30;
            let _e1054 = global_1.member;
            let _e1055 = (_e1054 - _e1052);
            let _e1056 = length(_e1055);
            let _e1058 = global_1.member_32;
            let _e1059 = dot(_e972, _e1058);
            let _e1061 = global_1.member_8;
            let _e1062 = normalize(_e1061);
            let _e1064 = global_1.member_23;
            let _e1065 = clamp(_e1064, 0f, 1f);
            let _e1072 = normalize(cross(_e1058, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e1058.z) > 0.98f)))));
            let _e1074 = normalize(cross(_e1072, _e1058));
            let _e1076 = global_1.member_11;
            let _e1079 = global_1.member_10;
            let _e1080 = normalize(_e1079);
            let _e1082 = global_1.member_12;
            let _e1085 = max(0.000001f, select(0.026f, _e1082, (_e1082 > 0f)));
            let _e1092 = normalize(cross(select(vec3<f32>(1f, 0f, 0f), vec3<f32>(0f, 1f, 0f), vec3((abs(_e1080.y) < 0.99f))), _e1080));
            let _e1093 = cross(_e1080, _e1092);
            let _e1099 = clamp(_e1059, -1f, 1f);
            let _e1104 = ((((asin(_e1099) * 0.31830987f) + 0.5f) * 2f) - 1f);
            let _e1110 = (0.5f + ((0.5f * sign(_e1104)) * sqrt(abs(_e1104))));
            let _e1111 = vec2<f32>(((atan2(dot(_e972, _e1074), dot(_e972, _e1072)) * 0.15915494f) + 0.5f), _e1110);
            let _e1116 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1111.x, clamp(_e1110, 0.001953125f, 0.9980469f)), 0f);
            let _e1117 = _e1116.xyz;
            let _e1118 = dot(_e972, _e1062);
            let _e1120 = global_1.member_9;
            phi_6297_ = 0f;
            if ((_e1120 > 0f) && (_e1118 > 0f)) {
                let _e1126 = max(_e1120, 0.000001f);
                let _e1127 = (_e1126 * 0.25f);
                phi_6297_ = (clamp((1f - smoothstep((_e1126 - _e1127), (_e1126 + _e1127), acos(clamp(_e1118, -1f, 1f)))), 0f, 1f) * (1f - _e1065));
            }
            let _e1136 = phi_6297_;
            let _e1138 = global_4.member;
            let _e1140 = global_4.member_1;
            switch bitcast<i32>(0u) {
                default: {
                    let _e1142 = (_e1056 > _e1140);
                    phi_6292_ = _e1099;
                    if _e1142 {
                        if (_e1099 >= 0f) {
                            phi_6295_ = vec3<f32>(1f, 1f, 1f);
                            break;
                        }
                        let _e1144 = (_e1056 * _e1099);
                        let _e1145 = (_e1099 < 0f);
                        phi_4924_ = _e1145;
                        if _e1145 {
                            phi_4924_ = (((_e1144 * _e1144) - ((_e1056 - _e1138) * (_e1056 + _e1138))) >= 0f);
                        }
                        let _e1153 = phi_4924_;
                        if _e1153 {
                            phi_6295_ = vec3<f32>(0f, 0f, 0f);
                            break;
                        }
                        let _e1158 = ((_e1144 * _e1144) - ((_e1056 - _e1140) * (_e1056 + _e1140)));
                        if (_e1158 <= 0f) {
                            phi_6295_ = vec3<f32>(1f, 1f, 1f);
                            break;
                        }
                        phi_6292_ = (-(sqrt(_e1158)) / _e1140);
                    }
                    let _e1164 = phi_6292_;
                    let _e1166 = clamp(select(_e1056, _e1140, _e1142), _e1138, _e1140);
                    let _e1167 = (_e1166 * _e1164);
                    let _e1168 = (_e1164 < 0f);
                    phi_4947_ = _e1168;
                    if _e1168 {
                        phi_4947_ = (((_e1167 * _e1167) - ((_e1166 - _e1138) * (_e1166 + _e1138))) >= 0f);
                    }
                    let _e1176 = phi_4947_;
                    if _e1176 {
                        phi_6295_ = vec3<f32>(0f, 0f, 0f);
                        break;
                    }
                    let _e1177 = textureDimensions(global_6, 0i);
                    let _e1179 = vec2<f32>(vec2<i32>(_e1177));
                    let _e1183 = sqrt(((_e1140 - _e1138) * (_e1140 + _e1138)));
                    let _e1188 = sqrt(max(((_e1166 - _e1138) * (_e1166 + _e1138)), 0f));
                    let _e1189 = (_e1140 - _e1166);
                    let _e1191 = (_e1189 * (_e1140 + _e1166));
                    let _e1195 = sqrt(max((_e1191 + (_e1167 * _e1167)), 0f));
                    if (_e1167 > 0f) {
                        phi_6294_ = (_e1191 / (_e1195 + _e1167));
                    } else {
                        phi_6294_ = (_e1195 - _e1167);
                    }
                    let _e1201 = phi_6294_;
                    let _e1223 = textureSampleLevel(global_6, global_5, vec2<f32>(((0.5f / _e1179.x) + (clamp(((_e1201 - _e1189) / max(((_e1188 + _e1183) - _e1189), 0.001f)), 0f, 1f) * (1f - (1f / _e1179.x)))), ((0.5f / _e1179.y) + (clamp((_e1188 / _e1183), 0f, 1f) * (1f - (1f / _e1179.y))))), 0f);
                    phi_6295_ = _e1223.xyz;
                    break;
                }
            }
            let _e1226 = phi_6295_;
            let _e1228 = global_1.member_1;
            let _e1231 = global.member_2;
            let _e1234 = (exp2(_e1228) * select(1f, _e1231, (_e1231 > 0f)));
            let _e1236 = global_1.member_17;
            let _e1237 = max(_e1120, 0.000001f);
            let _e1249 = global_1.member_16;
            phi_6380_ = vec3<f32>(0f, 0f, 0f);
            phi_6305_ = 0f;
            if (_e1076 > 0f) {
                let _e1253 = dot(_e972, _e1080);
                phi_6381_ = vec3<f32>(0f, 0f, 0f);
                phi_6306_ = 0f;
                if (_e1253 > cos((_e1085 * 1.02f))) {
                    let _e1263 = (_e972 - (_e1080 * _e1253));
                    let _e1272 = vec2<f32>((((dot(_e1263, _e1092) / _e1085) * 0.5f) + 0.5f), (0.5f - ((dot(_e1263, _e1093) / _e1085) * 0.5f)));
                    let _e1273 = textureSampleLevel(global_9, global_8, _e1272, 0f);
                    let _e1277 = dot(_e1062, _e1080);
                    let _e1281 = global_1.member_19;
                    let _e1284 = global_1.member_14;
                    let _e1286 = global.member;
                    let _e1290 = select(_e1284, _e1286, ((i32(_e1281) != 0i) && (_e1286 > 0f)));
                    let _e1292 = select(1f, _e1290, (_e1290 > 0f));
                    let _e1294 = global_1.member_15;
                    switch bitcast<i32>(0u) {
                        default: {
                            let _e1298 = (((_e1272 * 2f) - vec2<f32>(1f, 1f)) * vec2<f32>(1.1248595f, 1.1248595f));
                            let _e1299 = dot(_e1298, _e1298);
                            if (_e1299 > 1f) {
                                phi_6302_ = 0f;
                                break;
                            }
                            phi_6302_ = smoothstep(-0.04f, 0.04f, dot(vec3<f32>(_e1298.x, _e1298.y, sqrt(max(0f, (1f - _e1299)))), normalize(vec3<f32>(dot(_e1062, _e1092), -(dot(_e1062, _e1093)), -(_e1277)))));
                            break;
                        }
                    }
                    let _e1311 = phi_6302_;
                    let _e1319 = (_e1076 / (0.000064439846f * max((0.5f * (1f - _e1277)), 0.001f)));
                    let _e1321 = ((_e1319 * 0.00011f) * _e1292);
                    switch bitcast<i32>(0u) {
                        default: {
                            if !((_e1321 > 0.0225f)) {
                                phi_6303_ = 1f;
                                break;
                            }
                            phi_6303_ = ((0.0225f + (0.0225f * (1f - exp(((0.0225f - _e1321) * 44.444443f))))) / _e1321);
                            break;
                        }
                    }
                    let _e1333 = phi_6303_;
                    let _e1334 = (_e1319 * _e1292);
                    switch bitcast<i32>(0u) {
                        default: {
                            if !((_e1334 > 0.36f)) {
                                phi_6304_ = 1f;
                                break;
                            }
                            phi_6304_ = ((0.36f + (0.36f * (1f - exp(((0.36f - _e1334) * 2.7777777f))))) / _e1334);
                            break;
                        }
                    }
                    let _e1346 = phi_6304_;
                    let _e1358 = smoothstep(1f, 0.92f, (sqrt(max(0f, (2f * (1f - _e1253)))) / _e1085));
                    phi_6381_ = ((((mix((vec3<f32>(0.937f, 1.008f, 1.109f) * ((0.000055f * (_e1277 + 1f)) * _e1333)), (vec3<f32>(1.2142f, 0.9614f, 0.7521f) * _e1346), vec3(_e1311)) * ((_e1319 * (dot(_e1273.xyz, vec3<f32>(0.2126f, 0.7152f, 0.0722f)) * 2.832059f)) * exp2(_e1294))) * _e1358) * _e1273.w) * _e1226);
                    phi_6306_ = (_e1358 * _e1273.w);
                }
                let _e1365 = phi_6381_;
                let _e1367 = phi_6306_;
                phi_6380_ = _e1365;
                phi_6305_ = _e1367;
            }
            let _e1369 = phi_6380_;
            let _e1371 = phi_6305_;
            phi_6322_ = _e1117;
            if (_e1371 > 0f) {
                phi_6308_ = vec3<f32>(0f, 0f, 0f);
                phi_6307_ = 0i;
                loop {
                    let _e1374 = phi_6308_;
                    let _e1376 = phi_6307_;
                    local_4 = _e1374;
                    if (_e1376 < 4i) {
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        let _e1379 = (f32(_e1376) * 1.5707964f);
                        let _e1389 = ((_e1080 * cos(_e1085)) + (((_e1092 * cos(_e1379)) + (_e1093 * sin(_e1379))) * sin(_e1085)));
                        let _e1401 = ((((asin(clamp(dot(_e1389, _e1058), -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                        let _e1407 = (0.5f + ((0.5f * sign(_e1401)) * sqrt(abs(_e1401))));
                        let _e1408 = vec2<f32>(((atan2(dot(_e1389, _e1074), dot(_e1389, _e1072)) * 0.15915494f) + 0.5f), _e1407);
                        let _e1413 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1408.x, clamp(_e1407, 0.001953125f, 0.9980469f)), 0f);
                        phi_6308_ = (_e1374 + _e1413.xyz);
                        phi_6307_ = (_e1376 + 1i);
                    }
                }
                let _e1418 = local_4;
                phi_6322_ = mix(_e1117, (_e1418 * 0.25f), vec3(clamp((_e1371 * dot(_e1226, vec3<f32>(0.2126f, 0.7152f, 0.0722f))), 0f, 1f)));
            }
            let _e1426 = phi_6322_;
            let _e1428 = global_4.member_24;
            let _e1429 = (_e1428 == 2u);
            let _e1431 = global_4.member_8;
            let _e1433 = global_4.member_9;
            let _e1435 = global_4.member_10;
            let _e1437 = global_4.member_18;
            let _e1439 = global_4.member_23;
            let _e1441 = global_4.member_17;
            let _e1443 = global_4.member_13;
            let _e1444 = max(_e1433, 0f);
            let _e1446 = clamp(_e1065, 0f, 1f);
            let _e1448 = mix((_e1431 * _e1444), _e1435, vec3(_e1446));
            phi_6325_ = _e1426;
            if (_e1429 && (_e1059 < 0f)) {
                phi_6325_ = mix(mix(_e1448, _e1439, vec3(clamp(_e1437, 0f, 1f))), _e1448, vec3(clamp((-(_e1059) * max(_e1441, 0.001f)), 0f, 1f)));
            }
            let _e1461 = phi_6325_;
            phi_6326_ = _e1461;
            if ((_e1065 > 0f) && (_e1059 > select(-1f, 0f, _e1429))) {
                if _e1429 {
                    phi_6323_ = max(_e1059, 0f);
                } else {
                    phi_6323_ = abs(_e1059);
                }
                let _e1469 = phi_6323_;
                let _e1477 = fract((((normalize(_e972) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                let _e1482 = (_e1477 + vec3(dot(_e1477, (_e1477.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                phi_6326_ = (_e1461 + ((mix(_e1443, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e1469))) * (1f + ((fract(((_e1482.x * _e1482.y) * _e1482.z)) - 0.5f) * 0.05f))) * _e1446));
            }
            let _e1496 = phi_6326_;
            phi_6373_ = _e1496;
            if ((_e1428 == 1u) && (_e1059 < 0.005f)) {
                phi_6328_ = vec3<f32>(0f, 0f, 0f);
                phi_6327_ = 0i;
                loop {
                    let _e1501 = phi_6328_;
                    let _e1503 = phi_6327_;
                    local_5 = _e1501;
                    if (_e1503 < 16i) {
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        let _e1505 = f32(_e1503);
                        let _e1507 = ((_e1505 + 0.5f) * 0.0625f);
                        let _e1508 = sqrt(_e1507);
                        let _e1512 = (_e1505 * 2.3999631f);
                        let _e1525 = ((((asin(clamp(sqrt(max((1f - _e1507), 0f)), -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                        let _e1531 = (0.5f + ((0.5f * sign(_e1525)) * sqrt(abs(_e1525))));
                        let _e1532 = vec2<f32>(((atan2((_e1508 * sin(_e1512)), (_e1508 * cos(_e1512))) * 0.15915494f) + 0.5f), _e1531);
                        let _e1537 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1532.x, clamp(_e1531, 0.001953125f, 0.9980469f)), 0f);
                        phi_6328_ = (_e1501 + _e1537.xyz);
                        phi_6327_ = (_e1503 + 1i);
                    }
                }
                let _e1542 = local_5;
                let _e1545 = global_4.member_4;
                let _e1547 = global_4.member_2;
                let _e1549 = global_4.member_25;
                switch bitcast<i32>(0u) {
                    default: {
                        let _e1552 = (_e1056 - _e1138);
                        if (_e1552 <= (_e1138 * 0.0000008f)) {
                            if (_e1056 > 0f) {
                                phi_6352_ = (_e1055 / vec3(_e1056));
                            } else {
                                phi_6352_ = vec3<f32>(0f, 1f, 0f);
                            }
                            let _e1558 = phi_6352_;
                            phi_6367_ = 0f;
                            phi_6353_ = _e1558;
                        } else {
                            switch bitcast<i32>(0u) {
                                default: {
                                    let _e1560 = (_e1052 - _e1054);
                                    let _e1561 = dot(_e1560, _e972);
                                    let _e1563 = (_e1560 - (_e972 * _e1561));
                                    let _e1564 = dot(_e1563, _e1563);
                                    let _e1565 = (_e1138 * _e1138);
                                    if (_e1564 > _e1565) {
                                        phi_6331_ = f32();
                                        phi_6330_ = false;
                                        break;
                                    }
                                    phi_6331_ = (_e1561 - sqrt(max((_e1565 - _e1564), 0f)));
                                    phi_6330_ = true;
                                    break;
                                }
                            }
                            let _e1572 = phi_6331_;
                            let _e1574 = phi_6330_;
                            if (!(_e1574) || (_e1572 <= 0f)) {
                                phi_6372_ = _e1496;
                                break;
                            }
                            phi_6367_ = _e1572;
                            phi_6353_ = normalize(((_e1054 + (_e972 * _e1572)) - _e1052));
                        }
                        let _e1583 = phi_6367_;
                        let _e1585 = phi_6353_;
                        let _e1586 = dot(_e1585, _e1062);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e1588 = (_e1138 > _e1140);
                                phi_6357_ = _e1586;
                                if _e1588 {
                                    if (_e1586 >= 0f) {
                                        phi_6360_ = vec3<f32>(1f, 1f, 1f);
                                        break;
                                    }
                                    let _e1590 = (_e1138 * _e1586);
                                    let _e1591 = (_e1586 < 0f);
                                    phi_5956_ = _e1591;
                                    if _e1591 {
                                        phi_5956_ = (((_e1590 * _e1590) - ((_e1138 - _e1138) * (_e1138 + _e1138))) >= 0f);
                                    }
                                    let _e1599 = phi_5956_;
                                    if _e1599 {
                                        phi_6360_ = vec3<f32>(0f, 0f, 0f);
                                        break;
                                    }
                                    let _e1604 = ((_e1590 * _e1590) - ((_e1138 - _e1140) * (_e1138 + _e1140)));
                                    if (_e1604 <= 0f) {
                                        phi_6360_ = vec3<f32>(1f, 1f, 1f);
                                        break;
                                    }
                                    phi_6357_ = (-(sqrt(_e1604)) / _e1140);
                                }
                                let _e1610 = phi_6357_;
                                let _e1612 = clamp(select(_e1138, _e1140, _e1588), _e1138, _e1140);
                                let _e1613 = (_e1612 * _e1610);
                                let _e1614 = (_e1610 < 0f);
                                phi_5979_ = _e1614;
                                if _e1614 {
                                    phi_5979_ = (((_e1613 * _e1613) - ((_e1612 - _e1138) * (_e1612 + _e1138))) >= 0f);
                                }
                                let _e1622 = phi_5979_;
                                if _e1622 {
                                    phi_6360_ = vec3<f32>(0f, 0f, 0f);
                                    break;
                                }
                                let _e1623 = textureDimensions(global_6, 0i);
                                let _e1625 = vec2<f32>(vec2<i32>(_e1623));
                                let _e1629 = sqrt(((_e1140 - _e1138) * (_e1140 + _e1138)));
                                let _e1634 = sqrt(max(((_e1612 - _e1138) * (_e1612 + _e1138)), 0f));
                                let _e1635 = (_e1140 - _e1612);
                                let _e1637 = (_e1635 * (_e1140 + _e1612));
                                let _e1641 = sqrt(max((_e1637 + (_e1613 * _e1613)), 0f));
                                if (_e1613 > 0f) {
                                    phi_6359_ = (_e1637 / (_e1641 + _e1613));
                                } else {
                                    phi_6359_ = (_e1641 - _e1613);
                                }
                                let _e1647 = phi_6359_;
                                let _e1669 = textureSampleLevel(global_6, global_5, vec2<f32>(((0.5f / _e1625.x) + (clamp(((_e1647 - _e1635) / max(((_e1634 + _e1629) - _e1635), 0.001f)), 0f, 1f) * (1f - (1f / _e1625.x)))), ((0.5f / _e1625.y) + (clamp((_e1634 / _e1629), 0f, 1f) * (1f - (1f / _e1625.y))))), 0f);
                                phi_6360_ = _e1669.xyz;
                                break;
                            }
                        }
                        let _e1672 = phi_6360_;
                        phi_6372_ = mix(_e1496, mix(_e1496, ((((((((_e1431 * 0.31830987f) * max(_e1586, 0f)) * _e1672) * _e1249) * _e1236) + (_e1431 * (_e1542 * vec3<f32>(0.0625f, 0.0625f, 0.0625f)))) * _e1444) + (_e1435 * _e1446)), vec3(exp((-(_e1583) * ((dot(_e1545, vec3<f32>(0.299f, 0.587f, 0.114f)) * exp((-(_e1552) / _e1547))) * max(_e1549, 0f)))))), vec3(smoothstep(-0.004f, 0f, -(_e1059))));
                        break;
                    }
                }
                let _e1701 = phi_6372_;
                phi_6373_ = _e1701;
            }
            let _e1703 = phi_6373_;
            phi_6374_ = _e1703;
            if _e1429 {
                let _e1705 = global_4.member_15;
                let _e1707 = global_4.member_16;
                let _e1714 = global_4.member_11;
                let _e1716 = global_4.member_12;
                phi_6374_ = mix(_e1703, mix(_e1714, _e1716, vec3(_e1065)), vec3(clamp((1f - smoothstep(0f, max(mix(_e1705, _e1707, _e1065), 0.00001f), abs(_e1059))), 0f, 1f)));
            }
            let _e1723 = phi_6374_;
            let _e1726 = (((_e1723 + (((_e1249 * min((_e1236 / (3.1415927f * ((_e1237 * _e1237) + ((_e1237 * 0.05f) * (_e1237 * 0.25f))))), (32752f / max(_e1234, 0.000001f)))) * _e1136) * _e1226)) + _e1369) * _e1234);
            global_7 = vec4<f32>(_e1726.x, _e1726.y, _e1726.z, 1f);
            break;
        }
    }
    return;
}

@fragment
fn main(@location(0) param: vec2<f32>) -> @location(0) vec4<f32> {
    global_10 = param;
    function_();
    let _e3 = global_7;
    return _e3;
}
