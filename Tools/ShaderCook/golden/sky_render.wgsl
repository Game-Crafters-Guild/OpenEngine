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
    var phi_5902_: vec3<f32>;
    var phi_5860_: vec3<f32>;
    var phi_5861_: vec3<f32>;
    var phi_5862_: vec3<f32>;
    var phi_5866_: vec3<f32>;
    var phi_5864_: f32;
    var phi_5867_: vec3<f32>;
    var phi_5868_: vec3<f32>;
    var local: bool;
    var local_1: f32;
    var phi_5877_: vec3<f32>;
    var phi_5875_: f32;
    var phi_5878_: vec3<f32>;
    var phi_5879_: vec3<f32>;
    var local_2: bool;
    var local_3: f32;
    var phi_5883_: vec3<f32>;
    var phi_5881_: f32;
    var phi_5884_: vec3<f32>;
    var phi_5885_: vec3<f32>;
    var phi_5886_: vec3<f32>;
    var phi_2883_: bool;
    var phi_5887_: vec2<f32>;
    var phi_5892_: f32;
    var phi_5888_: f32;
    var phi_5898_: vec3<f32>;
    var phi_5894_: vec2<f32>;
    var phi_5893_: vec2<f32>;
    var phi_5895_: f32;
    var phi_5901_: vec3<f32>;
    var phi_5900_: vec3<f32>;
    var phi_5787_: f32;
    var phi_4606_: bool;
    var phi_5783_: f32;
    var phi_5784_: vec3<f32>;
    var phi_5789_: f32;
    var phi_5849_: vec3<f32>;
    var phi_5791_: f32;
    var phi_5848_: vec3<f32>;
    var phi_5790_: f32;
    var phi_5793_: vec3<f32>;
    var phi_5792_: i32;
    var local_4: vec3<f32>;
    var phi_5803_: vec3<f32>;
    var phi_5806_: vec3<f32>;
    var phi_5804_: f32;
    var phi_5807_: vec3<f32>;
    var phi_5809_: vec3<f32>;
    var phi_5808_: i32;
    var local_5: vec3<f32>;
    var phi_5829_: vec3<f32>;
    var phi_5812_: f32;
    var phi_5811_: bool;
    var phi_5838_: f32;
    var phi_5830_: vec3<f32>;
    var phi_5473_: bool;
    var phi_5831_: f32;
    var phi_5832_: vec3<f32>;
    var phi_5840_: vec3<f32>;
    var phi_5841_: vec3<f32>;
    var phi_5842_: vec3<f32>;

    switch bitcast<i32>(0u) {
        default: {
            let _e136 = global_10;
            let _e139 = ((_e136.x * 2f) - 1f);
            let _e143 = (((1f - _e136.y) * 2f) - 1f);
            let _e145 = global_1.member_21;
            let _e147 = global_1.member_20;
            let _e148 = max(_e147, 0.001f);
            if (_e145 <= 0f) {
                switch bitcast<i32>(0u) {
                    default: {
                        let _e152 = global_1.member_23;
                        let _e153 = clamp(_e152, 0f, 1f);
                        let _e155 = global_1.member_7;
                        let _e157 = (_e143 - clamp(_e155, -1f, 1f));
                        let _e160 = clamp(((1f - _e157) * 0.5f), 0f, 1f);
                        let _e163 = global_1.member_28[3u];
                        if (_e163 >= 0.5f) {
                            if (_e160 < 0.5f) {
                                let _e167 = global_1.member_28;
                                let _e170 = global_1.member_29;
                                phi_5902_ = mix(_e167.xyz, _e170.xyz, vec3(smoothstep(0f, 0.5f, _e160)));
                            } else {
                                let _e176 = global_1.member_29;
                                let _e179 = global_1.member_30;
                                phi_5902_ = mix(_e176.xyz, _e179.xyz, vec3(smoothstep(0.5f, 1f, _e160)));
                            }
                            let _e185 = phi_5902_;
                            let _e187 = global_1.member_1;
                            let _e190 = global.member_2;
                            let _e194 = (_e185 * (exp2(_e187) * select(1f, _e190, (_e190 > 0f))));
                            global_7 = vec4<f32>(_e194.x, _e194.y, _e194.z, 1f);
                            break;
                        }
                        let _e200 = global_1.member_32;
                        let _e202 = global_1.member_6;
                        let _e205 = (_e202 - (_e200 * dot(_e202, _e200)));
                        phi_5860_ = _e205;
                        if (dot(_e205, _e205) < 0.000001f) {
                            let _e209 = global_1.member_4;
                            phi_5860_ = (_e209 - (_e200 * dot(_e209, _e200)));
                        }
                        let _e214 = phi_5860_;
                        phi_5861_ = _e214;
                        if (dot(_e214, _e214) < 0.000001f) {
                            let _e218 = global_1.member_2;
                            phi_5861_ = (_e218 - (_e200 * dot(_e218, _e200)));
                        }
                        let _e223 = phi_5861_;
                        phi_5862_ = _e223;
                        if (dot(_e223, _e223) < 0.000001f) {
                            let _e230 = select(vec3<f32>(1f, 0f, 0f), vec3<f32>(0f, 0f, 1f), vec3((abs(_e200.z) < 0.98f)));
                            phi_5862_ = (_e230 - (_e200 * dot(_e230, _e200)));
                        }
                        let _e235 = phi_5862_;
                        let _e236 = normalize(_e235);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e240 = global_1.member_26[1u];
                                let _e241 = (_e240 >= 0f);
                                local = _e241;
                                local_1 = _e240;
                                local_2 = _e241;
                                local_3 = _e240;
                                if _e241 {
                                    let _e244 = global_1.member_26[0u];
                                    let _e245 = sin(_e244);
                                    let _e246 = cos(_e244);
                                    let _e263 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e245 * _e200.x) + (_e246 * _e200.z)), ((_e246 * _e200.x) - (_e245 * _e200.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e200.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    phi_5868_ = (_e263.xyz * _e240);
                                    break;
                                }
                                let _e272 = normalize(cross(_e200, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e200.z) > 0.98f)))));
                                let _e276 = dot(_e200, _e200);
                                let _e286 = ((((asin(clamp(_e276, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e292 = (0.5f + ((0.5f * sign(_e286)) * sqrt(abs(_e286))));
                                let _e293 = vec2<f32>(((atan2(dot(_e200, normalize(cross(_e272, _e200))), dot(_e200, _e272)) * 0.15915494f) + 0.5f), _e292);
                                let _e298 = textureSampleLevel(global_3, global_2, vec2<f32>(_e293.x, clamp(_e292, 0.001953125f, 0.9980469f)), 0f);
                                let _e301 = global_4.member_24;
                                let _e302 = (_e301 == 2u);
                                let _e304 = global_4.member_8;
                                let _e306 = global_4.member_9;
                                let _e308 = global_4.member_10;
                                let _e310 = global_4.member_18;
                                let _e312 = global_4.member_23;
                                let _e314 = global_4.member_17;
                                let _e316 = global_4.member_13;
                                let _e319 = clamp(_e153, 0f, 1f);
                                let _e321 = mix((_e304 * max(_e306, 0f)), _e308, vec3(_e319));
                                phi_5866_ = _e298.xyz;
                                if (_e302 && (_e276 < 0f)) {
                                    phi_5866_ = mix(mix(_e321, _e312, vec3(clamp(_e310, 0f, 1f))), _e321, vec3(clamp((-(_e276) * max(_e314, 0.001f)), 0f, 1f)));
                                }
                                let _e334 = phi_5866_;
                                phi_5867_ = _e334;
                                if ((_e153 > 0f) && (_e276 > select(-1f, 0f, _e302))) {
                                    if _e302 {
                                        phi_5864_ = max(_e276, 0f);
                                    } else {
                                        phi_5864_ = abs(_e276);
                                    }
                                    let _e342 = phi_5864_;
                                    let _e350 = fract((((normalize(_e200) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e355 = (_e350 + vec3(dot(_e350, (_e350.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_5867_ = (_e334 + ((mix(_e316, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e342))) * (1f + ((fract(((_e355.x * _e355.y) * _e355.z)) - 0.5f) * 0.05f))) * _e319));
                                }
                                let _e369 = phi_5867_;
                                phi_5868_ = _e369;
                                break;
                            }
                        }
                        let _e371 = phi_5868_;
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e374 = local;
                                if _e374 {
                                    let _e377 = global_1.member_26[0u];
                                    let _e378 = sin(_e377);
                                    let _e379 = cos(_e377);
                                    let _e396 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e378 * _e236.x) + (_e379 * _e236.z)), ((_e379 * _e236.x) - (_e378 * _e236.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e236.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    let _e399 = local_1;
                                    phi_5879_ = (_e396.xyz * _e399);
                                    break;
                                }
                                let _e407 = normalize(cross(_e200, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e200.z) > 0.98f)))));
                                let _e411 = dot(_e236, _e200);
                                let _e421 = ((((asin(clamp(_e411, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e427 = (0.5f + ((0.5f * sign(_e421)) * sqrt(abs(_e421))));
                                let _e428 = vec2<f32>(((atan2(dot(_e236, normalize(cross(_e407, _e200))), dot(_e236, _e407)) * 0.15915494f) + 0.5f), _e427);
                                let _e433 = textureSampleLevel(global_3, global_2, vec2<f32>(_e428.x, clamp(_e427, 0.001953125f, 0.9980469f)), 0f);
                                let _e436 = global_4.member_24;
                                let _e437 = (_e436 == 2u);
                                let _e439 = global_4.member_8;
                                let _e441 = global_4.member_9;
                                let _e443 = global_4.member_10;
                                let _e445 = global_4.member_18;
                                let _e447 = global_4.member_23;
                                let _e449 = global_4.member_17;
                                let _e451 = global_4.member_13;
                                let _e454 = clamp(_e153, 0f, 1f);
                                let _e456 = mix((_e439 * max(_e441, 0f)), _e443, vec3(_e454));
                                phi_5877_ = _e433.xyz;
                                if (_e437 && (_e411 < 0f)) {
                                    phi_5877_ = mix(mix(_e456, _e447, vec3(clamp(_e445, 0f, 1f))), _e456, vec3(clamp((-(_e411) * max(_e449, 0.001f)), 0f, 1f)));
                                }
                                let _e469 = phi_5877_;
                                phi_5878_ = _e469;
                                if ((_e153 > 0f) && (_e411 > select(-1f, 0f, _e437))) {
                                    if _e437 {
                                        phi_5875_ = max(_e411, 0f);
                                    } else {
                                        phi_5875_ = abs(_e411);
                                    }
                                    let _e477 = phi_5875_;
                                    let _e485 = fract((((normalize(_e236) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e490 = (_e485 + vec3(dot(_e485, (_e485.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_5878_ = (_e469 + ((mix(_e451, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e477))) * (1f + ((fract(((_e490.x * _e490.y) * _e490.z)) - 0.5f) * 0.05f))) * _e454));
                                }
                                let _e504 = phi_5878_;
                                phi_5879_ = _e504;
                                break;
                            }
                        }
                        let _e506 = phi_5879_;
                        let _e507 = -(_e200);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e510 = local_2;
                                if _e510 {
                                    let _e513 = global_1.member_26[0u];
                                    let _e514 = sin(_e513);
                                    let _e515 = cos(_e513);
                                    let _e532 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e514 * _e507.x) + (_e515 * _e507.z)), ((_e515 * _e507.x) - (_e514 * _e507.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e507.y, -1f, 1f)) * 0.31830987f)), 0f);
                                    let _e535 = local_3;
                                    phi_5885_ = (_e532.xyz * _e535);
                                    break;
                                }
                                let _e543 = normalize(cross(_e200, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e200.z) > 0.98f)))));
                                let _e547 = dot(_e507, _e200);
                                let _e557 = ((((asin(clamp(_e547, -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                                let _e563 = (0.5f + ((0.5f * sign(_e557)) * sqrt(abs(_e557))));
                                let _e564 = vec2<f32>(((atan2(dot(_e507, normalize(cross(_e543, _e200))), dot(_e507, _e543)) * 0.15915494f) + 0.5f), _e563);
                                let _e569 = textureSampleLevel(global_3, global_2, vec2<f32>(_e564.x, clamp(_e563, 0.001953125f, 0.9980469f)), 0f);
                                let _e572 = global_4.member_24;
                                let _e573 = (_e572 == 2u);
                                let _e575 = global_4.member_8;
                                let _e577 = global_4.member_9;
                                let _e579 = global_4.member_10;
                                let _e581 = global_4.member_18;
                                let _e583 = global_4.member_23;
                                let _e585 = global_4.member_17;
                                let _e587 = global_4.member_13;
                                let _e590 = clamp(_e153, 0f, 1f);
                                let _e592 = mix((_e575 * max(_e577, 0f)), _e579, vec3(_e590));
                                phi_5883_ = _e569.xyz;
                                if (_e573 && (_e547 < 0f)) {
                                    phi_5883_ = mix(mix(_e592, _e583, vec3(clamp(_e581, 0f, 1f))), _e592, vec3(clamp((-(_e547) * max(_e585, 0.001f)), 0f, 1f)));
                                }
                                let _e605 = phi_5883_;
                                phi_5884_ = _e605;
                                if ((_e153 > 0f) && (_e547 > select(-1f, 0f, _e573))) {
                                    if _e573 {
                                        phi_5881_ = max(_e547, 0f);
                                    } else {
                                        phi_5881_ = abs(_e547);
                                    }
                                    let _e613 = phi_5881_;
                                    let _e621 = fract((((normalize(_e507) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                                    let _e626 = (_e621 + vec3(dot(_e621, (_e621.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                                    phi_5884_ = (_e605 + ((mix(_e587, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e613))) * (1f + ((fract(((_e626.x * _e626.y) * _e626.z)) - 0.5f) * 0.05f))) * _e590));
                                }
                                let _e640 = phi_5884_;
                                phi_5885_ = _e640;
                                break;
                            }
                        }
                        let _e642 = phi_5885_;
                        if (_e160 < 0.5f) {
                            phi_5886_ = mix(_e371, _e506, vec3(smoothstep(0f, 0.5f, _e160)));
                        } else {
                            phi_5886_ = mix(_e506, _e642, vec3(smoothstep(0.5f, 1f, _e160)));
                        }
                        let _e651 = phi_5886_;
                        let _e653 = global_4.member_15;
                        let _e655 = global_4.member_16;
                        let _e664 = mix(_e651, _e506, vec3(clamp((1f - smoothstep(0f, max((mix(_e653, _e655, _e153) * 3f), 0.015f), abs(_e157))), 0f, 1f)));
                        let _e666 = global_1.member_8;
                        let _e667 = normalize(_e666);
                        let _e669 = global_1.member_9;
                        let _e670 = (_e669 > 0f);
                        phi_2883_ = _e670;
                        if _e670 {
                            phi_2883_ = (_e667.y > -0.18f);
                        }
                        let _e674 = phi_2883_;
                        phi_5898_ = _e664;
                        if (_e674 && (_e153 < 0.98f)) {
                            let _e678 = global_1.member_2;
                            let _e679 = normalize(_e678);
                            let _e681 = global_1.member_4;
                            let _e682 = normalize(_e681);
                            let _e685 = global_1.member_3;
                            let _e689 = max(((_e669 * max(_e685, 0.1f)) * 16f), 0.055f);
                            let _e691 = global_1.member_13;
                            if (_e691 > 0.5f) {
                                let _e695 = vec2<f32>(dot(_e667, _e679), dot(_e667, _e682));
                                let _e696 = length(_e695);
                                phi_5887_ = _e695;
                                if (_e696 > 0.82f) {
                                    phi_5887_ = (_e695 * (0.82f / _e696));
                                }
                                let _e701 = phi_5887_;
                                let _e708 = vec2<f32>(((_e139 - (_e701.x / _e148)) * _e148), (_e157 - _e701.y));
                                let _e710 = -(dot(_e708, _e708));
                                let _e711 = (_e689 * _e689);
                                phi_5892_ = exp((_e710 / max(_e711, 0.000001f)));
                                phi_5888_ = exp((_e710 / max((_e711 * 26f), 0.000001f)));
                            } else {
                                let _e725 = vec2<f32>(((_e139 - (dot(_e667, _e679) / _e148)) * _e148), (_e157 - dot(_e667, _e682)));
                                let _e727 = smoothstep(-0.05f, 0.05f, dot(_e667, normalize(_e202)));
                                let _e729 = -(dot(_e725, _e725));
                                let _e730 = (_e689 * _e689);
                                phi_5892_ = (exp((_e729 / max(_e730, 0.000001f))) * _e727);
                                phi_5888_ = (exp((_e729 / max((_e730 * 26f), 0.000001f))) * _e727);
                            }
                            let _e741 = phi_5892_;
                            let _e743 = phi_5888_;
                            let _e745 = smoothstep(-0.05f, 0.05f, _e667.y);
                            let _e746 = smoothstep(-0.006f, 0.006f, _e157);
                            let _e747 = (1f - _e153);
                            let _e751 = global_1.member_16;
                            let _e755 = global_1.member_17;
                            phi_5898_ = ((_e664 + (((mix(_e751, vec3<f32>(1f, 0.48f, 0.18f), vec3((1f - smoothstep(0.04f, 0.55f, _e667.y)))) * ((clamp((_e755 * 0.018f), 0f, 1.2f) * _e745) * _e747)) * _e743) * _e746)) + (((_e751 * (((_e755 * 0.4f) * _e745) * _e747)) * _e741) * _e746));
                        }
                        let _e772 = phi_5898_;
                        let _e774 = global_1.member_10;
                        let _e775 = normalize(_e774);
                        let _e777 = smoothstep(-0.18f, 0.02f, _e775.y);
                        let _e779 = global_1.member_11;
                        phi_5900_ = _e772;
                        if ((_e779 > 0f) && (_e777 > 0f)) {
                            let _e784 = global_1.member_2;
                            let _e785 = normalize(_e784);
                            let _e787 = global_1.member_4;
                            let _e788 = normalize(_e787);
                            let _e791 = vec2<f32>(dot(_e775, _e785), dot(_e775, _e788));
                            let _e793 = global_1.member_13;
                            phi_5893_ = _e791;
                            if (_e793 > 0.5f) {
                                let _e795 = length(_e791);
                                phi_5894_ = _e791;
                                if (_e795 > 0.82f) {
                                    phi_5894_ = (_e791 * (0.82f / _e795));
                                }
                                let _e800 = phi_5894_;
                                phi_5893_ = _e800;
                            }
                            let _e802 = phi_5893_;
                            let _e807 = global_1.member_12;
                            let _e810 = global_1.member_5;
                            let _e813 = max(((_e807 * 6f) * max(_e810, 0.1f)), 0.05f);
                            let _e817 = vec2<f32>(((_e139 - (_e802.x / _e148)) * _e148), (_e157 - _e802.y));
                            let _e820 = smoothstep(-0.006f, 0.006f, _e157);
                            let _e821 = smoothstep(1f, 0.92f, (length(_e817) / _e813));
                            phi_5901_ = _e772;
                            if ((_e821 * _e820) > 0f) {
                                let _e827 = (((_e817 / vec2(_e813)) * 0.5f) + vec2<f32>(0.5f, 0.5f));
                                let _e832 = vec2<f32>(_e827.x, (1f - _e827.y));
                                let _e833 = textureSampleLevel(global_9, global_8, _e832, 0f);
                                let _e837 = dot(_e667, _e775);
                                let _e841 = global_1.member_15;
                                switch bitcast<i32>(0u) {
                                    default: {
                                        let _e845 = (((_e832 * 2f) - vec2<f32>(1f, 1f)) * vec2<f32>(1.1248595f, 1.1248595f));
                                        let _e846 = dot(_e845, _e845);
                                        if (_e846 > 1f) {
                                            phi_5895_ = 0f;
                                            break;
                                        }
                                        phi_5895_ = smoothstep(-0.04f, 0.04f, dot(vec3<f32>(_e845.x, _e845.y, sqrt(max(0f, (1f - _e846)))), normalize(vec3<f32>(dot(_e667, _e785), -(dot(_e667, _e788)), -(_e837)))));
                                        break;
                                    }
                                }
                                let _e858 = phi_5895_;
                                phi_5901_ = (_e772 + (((((mix((vec3<f32>(0.937f, 1.008f, 1.109f) * (0.000055f * (_e837 + 1f))), vec3<f32>(1.2142f, 0.9614f, 0.7521f), vec3(_e858)) * (((_e779 / (0.000064439846f * max((0.5f * (1f - _e837)), 0.001f))) * (dot(_e833.xyz, vec3<f32>(0.2126f, 0.7152f, 0.0722f)) * 2.832059f)) * exp2(_e841))) * _e821) * _e833.w) * _e820) * _e777));
                            }
                            let _e883 = phi_5901_;
                            phi_5900_ = _e883;
                        }
                        let _e885 = phi_5900_;
                        let _e887 = global_1.member_1;
                        let _e890 = global.member_2;
                        let _e894 = (_e885 * (exp2(_e887) * select(1f, _e890, (_e890 > 0f))));
                        global_7 = vec4<f32>(_e894.x, _e894.y, _e894.z, 1f);
                        break;
                    }
                }
                break;
            }
            let _e900 = global_1.member_2;
            let _e903 = global_1.member_4;
            let _e906 = global_1.member_6;
            let _e912 = normalize(vec3<f32>(((_e139 * _e148) * _e145), (_e143 * _e145), -1f));
            let _e922 = normalize((((normalize(_e900) * _e912.x) + (normalize(_e903) * _e912.y)) + (normalize(_e906) * -(_e912.z))));
            let _e925 = global_1.member_28[3u];
            if (_e925 >= 0.5f) {
                let _e928 = max(_e922.y, 0f);
                let _e930 = max(-(_e922.y), 0f);
                let _e934 = global_1.member_28;
                let _e938 = global_1.member_29;
                let _e943 = global_1.member_30;
                let _e948 = global_1.member_1;
                let _e951 = global.member_2;
                let _e955 = ((((_e934.xyz * _e928) + (_e938.xyz * ((1f - _e928) - _e930))) + (_e943.xyz * _e930)) * (exp2(_e948) * select(1f, _e951, (_e951 > 0f))));
                global_7 = vec4<f32>(_e955.x, _e955.y, _e955.z, 1f);
                break;
            }
            let _e962 = global_1.member_26[1u];
            if (_e962 >= 0f) {
                let _e966 = global_1.member_26[0u];
                let _e967 = sin(_e966);
                let _e968 = cos(_e966);
                let _e985 = textureSampleLevel(global_3, global_2, vec2<f32>(((atan2(((_e967 * _e922.x) + (_e968 * _e922.z)), ((_e968 * _e922.x) - (_e967 * _e922.z))) * 0.15915494f) + 0.5f), (acos(clamp(_e922.y, -1f, 1f)) * 0.31830987f)), 0f);
                let _e989 = global_1.member_1;
                let _e992 = global.member_2;
                let _e996 = ((_e985.xyz * _e962) * (exp2(_e989) * select(1f, _e992, (_e992 > 0f))));
                global_7 = vec4<f32>(_e996.x, _e996.y, _e996.z, 1f);
                break;
            }
            let _e1002 = global_4.member_30;
            let _e1004 = global_1.member;
            let _e1005 = (_e1004 - _e1002);
            let _e1006 = length(_e1005);
            let _e1008 = global_1.member_32;
            let _e1009 = dot(_e922, _e1008);
            let _e1011 = global_1.member_8;
            let _e1012 = normalize(_e1011);
            let _e1014 = global_1.member_23;
            let _e1015 = clamp(_e1014, 0f, 1f);
            let _e1022 = normalize(cross(_e1008, select(vec3<f32>(0f, 0f, 1f), vec3<f32>(1f, 0f, 0f), vec3((abs(_e1008.z) > 0.98f)))));
            let _e1024 = normalize(cross(_e1022, _e1008));
            let _e1026 = global_1.member_11;
            let _e1029 = global_1.member_10;
            let _e1030 = normalize(_e1029);
            let _e1032 = global_1.member_12;
            let _e1035 = max(0.000001f, select(0.026f, _e1032, (_e1032 > 0f)));
            let _e1042 = normalize(cross(select(vec3<f32>(1f, 0f, 0f), vec3<f32>(0f, 1f, 0f), vec3((abs(_e1030.y) < 0.99f))), _e1030));
            let _e1043 = cross(_e1030, _e1042);
            let _e1049 = clamp(_e1009, -1f, 1f);
            let _e1054 = ((((asin(_e1049) * 0.31830987f) + 0.5f) * 2f) - 1f);
            let _e1060 = (0.5f + ((0.5f * sign(_e1054)) * sqrt(abs(_e1054))));
            let _e1061 = vec2<f32>(((atan2(dot(_e922, _e1024), dot(_e922, _e1022)) * 0.15915494f) + 0.5f), _e1060);
            let _e1066 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1061.x, clamp(_e1060, 0.001953125f, 0.9980469f)), 0f);
            let _e1067 = _e1066.xyz;
            let _e1068 = dot(_e922, _e1012);
            let _e1070 = global_1.member_9;
            phi_5787_ = 0f;
            if ((_e1070 > 0f) && (_e1068 > 0f)) {
                let _e1076 = max(_e1070, 0.000001f);
                let _e1077 = (_e1076 * 0.25f);
                phi_5787_ = (clamp((1f - smoothstep((_e1076 - _e1077), (_e1076 + _e1077), acos(clamp(_e1068, -1f, 1f)))), 0f, 1f) * (1f - _e1015));
            }
            let _e1086 = phi_5787_;
            let _e1088 = global_4.member;
            let _e1090 = global_4.member_1;
            switch bitcast<i32>(0u) {
                default: {
                    let _e1092 = clamp(_e1006, _e1088, _e1090);
                    let _e1093 = (_e1092 * _e1049);
                    let _e1094 = (_e1049 < 0f);
                    phi_4606_ = _e1094;
                    if _e1094 {
                        phi_4606_ = (((_e1093 * _e1093) - ((_e1092 - _e1088) * (_e1092 + _e1088))) >= 0f);
                    }
                    let _e1102 = phi_4606_;
                    if _e1102 {
                        phi_5784_ = vec3<f32>(0f, 0f, 0f);
                        break;
                    }
                    let _e1103 = textureDimensions(global_6, 0i);
                    let _e1105 = vec2<f32>(vec2<i32>(_e1103));
                    let _e1109 = sqrt(((_e1090 - _e1088) * (_e1090 + _e1088)));
                    let _e1114 = sqrt(max(((_e1092 - _e1088) * (_e1092 + _e1088)), 0f));
                    let _e1115 = (_e1090 - _e1092);
                    let _e1117 = (_e1115 * (_e1090 + _e1092));
                    let _e1121 = sqrt(max((_e1117 + (_e1093 * _e1093)), 0f));
                    if (_e1093 > 0f) {
                        phi_5783_ = (_e1117 / (_e1121 + _e1093));
                    } else {
                        phi_5783_ = (_e1121 - _e1093);
                    }
                    let _e1127 = phi_5783_;
                    let _e1149 = textureSampleLevel(global_6, global_5, vec2<f32>(((0.5f / _e1105.x) + (clamp(((_e1127 - _e1115) / max(((_e1114 + _e1109) - _e1115), 0.001f)), 0f, 1f) * (1f - (1f / _e1105.x)))), ((0.5f / _e1105.y) + (clamp((_e1114 / _e1109), 0f, 1f) * (1f - (1f / _e1105.y))))), 0f);
                    phi_5784_ = _e1149.xyz;
                    break;
                }
            }
            let _e1152 = phi_5784_;
            let _e1154 = global_1.member_1;
            let _e1157 = global.member_2;
            let _e1160 = (exp2(_e1154) * select(1f, _e1157, (_e1157 > 0f)));
            let _e1162 = global_1.member_17;
            let _e1163 = max(_e1070, 0.000001f);
            let _e1175 = global_1.member_16;
            phi_5848_ = vec3<f32>(0f, 0f, 0f);
            phi_5790_ = 0f;
            if (_e1026 > 0f) {
                let _e1179 = dot(_e922, _e1030);
                phi_5849_ = vec3<f32>(0f, 0f, 0f);
                phi_5791_ = 0f;
                if (_e1179 > cos((_e1035 * 1.02f))) {
                    let _e1189 = (_e922 - (_e1030 * _e1179));
                    let _e1198 = vec2<f32>((((dot(_e1189, _e1042) / _e1035) * 0.5f) + 0.5f), (0.5f - ((dot(_e1189, _e1043) / _e1035) * 0.5f)));
                    let _e1199 = textureSampleLevel(global_9, global_8, _e1198, 0f);
                    let _e1203 = dot(_e1012, _e1030);
                    let _e1207 = global_1.member_15;
                    switch bitcast<i32>(0u) {
                        default: {
                            let _e1211 = (((_e1198 * 2f) - vec2<f32>(1f, 1f)) * vec2<f32>(1.1248595f, 1.1248595f));
                            let _e1212 = dot(_e1211, _e1211);
                            if (_e1212 > 1f) {
                                phi_5789_ = 0f;
                                break;
                            }
                            phi_5789_ = smoothstep(-0.04f, 0.04f, dot(vec3<f32>(_e1211.x, _e1211.y, sqrt(max(0f, (1f - _e1212)))), normalize(vec3<f32>(dot(_e1012, _e1042), -(dot(_e1012, _e1043)), -(_e1203)))));
                            break;
                        }
                    }
                    let _e1224 = phi_5789_;
                    let _e1242 = smoothstep(1f, 0.92f, (sqrt(max(0f, (2f * (1f - _e1179)))) / _e1035));
                    phi_5849_ = ((((mix((vec3<f32>(0.937f, 1.008f, 1.109f) * (0.000055f * (_e1203 + 1f))), vec3<f32>(1.2142f, 0.9614f, 0.7521f), vec3(_e1224)) * (((_e1026 / (0.000064439846f * max((0.5f * (1f - _e1203)), 0.001f))) * (dot(_e1199.xyz, vec3<f32>(0.2126f, 0.7152f, 0.0722f)) * 2.832059f)) * exp2(_e1207))) * _e1242) * _e1199.w) * _e1152);
                    phi_5791_ = (_e1242 * _e1199.w);
                }
                let _e1249 = phi_5849_;
                let _e1251 = phi_5791_;
                phi_5848_ = _e1249;
                phi_5790_ = _e1251;
            }
            let _e1253 = phi_5848_;
            let _e1255 = phi_5790_;
            phi_5803_ = _e1067;
            if (_e1255 > 0f) {
                phi_5793_ = vec3<f32>(0f, 0f, 0f);
                phi_5792_ = 0i;
                loop {
                    let _e1258 = phi_5793_;
                    let _e1260 = phi_5792_;
                    local_4 = _e1258;
                    if (_e1260 < 4i) {
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        let _e1263 = (f32(_e1260) * 1.5707964f);
                        let _e1273 = ((_e1030 * cos(_e1035)) + (((_e1042 * cos(_e1263)) + (_e1043 * sin(_e1263))) * sin(_e1035)));
                        let _e1285 = ((((asin(clamp(dot(_e1273, _e1008), -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                        let _e1291 = (0.5f + ((0.5f * sign(_e1285)) * sqrt(abs(_e1285))));
                        let _e1292 = vec2<f32>(((atan2(dot(_e1273, _e1024), dot(_e1273, _e1022)) * 0.15915494f) + 0.5f), _e1291);
                        let _e1297 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1292.x, clamp(_e1291, 0.001953125f, 0.9980469f)), 0f);
                        phi_5793_ = (_e1258 + _e1297.xyz);
                        phi_5792_ = (_e1260 + 1i);
                    }
                }
                let _e1302 = local_4;
                phi_5803_ = mix(_e1067, (_e1302 * 0.25f), vec3(clamp((_e1255 * dot(_e1152, vec3<f32>(0.2126f, 0.7152f, 0.0722f))), 0f, 1f)));
            }
            let _e1310 = phi_5803_;
            let _e1312 = global_4.member_24;
            let _e1313 = (_e1312 == 2u);
            let _e1315 = global_4.member_8;
            let _e1317 = global_4.member_9;
            let _e1319 = global_4.member_10;
            let _e1321 = global_4.member_18;
            let _e1323 = global_4.member_23;
            let _e1325 = global_4.member_17;
            let _e1327 = global_4.member_13;
            let _e1328 = max(_e1317, 0f);
            let _e1330 = clamp(_e1015, 0f, 1f);
            let _e1332 = mix((_e1315 * _e1328), _e1319, vec3(_e1330));
            phi_5806_ = _e1310;
            if (_e1313 && (_e1009 < 0f)) {
                phi_5806_ = mix(mix(_e1332, _e1323, vec3(clamp(_e1321, 0f, 1f))), _e1332, vec3(clamp((-(_e1009) * max(_e1325, 0.001f)), 0f, 1f)));
            }
            let _e1345 = phi_5806_;
            phi_5807_ = _e1345;
            if ((_e1015 > 0f) && (_e1009 > select(-1f, 0f, _e1313))) {
                if _e1313 {
                    phi_5804_ = max(_e1009, 0f);
                } else {
                    phi_5804_ = abs(_e1009);
                }
                let _e1353 = phi_5804_;
                let _e1361 = fract((((normalize(_e922) * 37f) * 0.3183099f) + vec3<f32>(0.1f, 0.2f, 0.3f)));
                let _e1366 = (_e1361 + vec3(dot(_e1361, (_e1361.yzx + vec3<f32>(19.19f, 19.19f, 19.19f)))));
                phi_5807_ = (_e1345 + ((mix(_e1327, vec3<f32>(0.000000698f, 0.00000085f, 0.000001163f), vec3(smoothstep(0f, 0.85f, _e1353))) * (1f + ((fract(((_e1366.x * _e1366.y) * _e1366.z)) - 0.5f) * 0.05f))) * _e1330));
            }
            let _e1380 = phi_5807_;
            phi_5841_ = _e1380;
            if ((_e1312 == 1u) && (_e1009 < 0.005f)) {
                phi_5809_ = vec3<f32>(0f, 0f, 0f);
                phi_5808_ = 0i;
                loop {
                    let _e1385 = phi_5809_;
                    let _e1387 = phi_5808_;
                    local_5 = _e1385;
                    if (_e1387 < 16i) {
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        let _e1389 = f32(_e1387);
                        let _e1391 = ((_e1389 + 0.5f) * 0.0625f);
                        let _e1392 = sqrt(_e1391);
                        let _e1396 = (_e1389 * 2.3999631f);
                        let _e1409 = ((((asin(clamp(sqrt(max((1f - _e1391), 0f)), -1f, 1f)) * 0.31830987f) + 0.5f) * 2f) - 1f);
                        let _e1415 = (0.5f + ((0.5f * sign(_e1409)) * sqrt(abs(_e1409))));
                        let _e1416 = vec2<f32>(((atan2((_e1392 * sin(_e1396)), (_e1392 * cos(_e1396))) * 0.15915494f) + 0.5f), _e1415);
                        let _e1421 = textureSampleLevel(global_3, global_2, vec2<f32>(_e1416.x, clamp(_e1415, 0.001953125f, 0.9980469f)), 0f);
                        phi_5809_ = (_e1385 + _e1421.xyz);
                        phi_5808_ = (_e1387 + 1i);
                    }
                }
                let _e1426 = local_5;
                let _e1429 = global_4.member_4;
                let _e1431 = global_4.member_2;
                let _e1433 = global_4.member_25;
                switch bitcast<i32>(0u) {
                    default: {
                        let _e1436 = (_e1006 - _e1088);
                        if (_e1436 <= (_e1088 * 0.0000008f)) {
                            if (_e1006 > 0f) {
                                phi_5829_ = (_e1005 / vec3(_e1006));
                            } else {
                                phi_5829_ = vec3<f32>(0f, 1f, 0f);
                            }
                            let _e1442 = phi_5829_;
                            phi_5838_ = 0f;
                            phi_5830_ = _e1442;
                        } else {
                            switch bitcast<i32>(0u) {
                                default: {
                                    let _e1444 = (_e1002 - _e1004);
                                    let _e1445 = dot(_e1444, _e922);
                                    let _e1447 = (_e1444 - (_e922 * _e1445));
                                    let _e1448 = dot(_e1447, _e1447);
                                    let _e1449 = (_e1088 * _e1088);
                                    if (_e1448 > _e1449) {
                                        phi_5812_ = f32();
                                        phi_5811_ = false;
                                        break;
                                    }
                                    phi_5812_ = (_e1445 - sqrt(max((_e1449 - _e1448), 0f)));
                                    phi_5811_ = true;
                                    break;
                                }
                            }
                            let _e1456 = phi_5812_;
                            let _e1458 = phi_5811_;
                            if (!(_e1458) || (_e1456 <= 0f)) {
                                phi_5840_ = _e1380;
                                break;
                            }
                            phi_5838_ = _e1456;
                            phi_5830_ = normalize(((_e1004 + (_e922 * _e1456)) - _e1002));
                        }
                        let _e1467 = phi_5838_;
                        let _e1469 = phi_5830_;
                        let _e1470 = dot(_e1469, _e1012);
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e1472 = clamp(_e1088, _e1088, _e1090);
                                let _e1473 = (_e1472 * _e1470);
                                let _e1474 = (_e1470 < 0f);
                                phi_5473_ = _e1474;
                                if _e1474 {
                                    phi_5473_ = (((_e1473 * _e1473) - ((_e1472 - _e1088) * (_e1472 + _e1088))) >= 0f);
                                }
                                let _e1482 = phi_5473_;
                                if _e1482 {
                                    phi_5832_ = vec3<f32>(0f, 0f, 0f);
                                    break;
                                }
                                let _e1483 = textureDimensions(global_6, 0i);
                                let _e1485 = vec2<f32>(vec2<i32>(_e1483));
                                let _e1489 = sqrt(((_e1090 - _e1088) * (_e1090 + _e1088)));
                                let _e1494 = sqrt(max(((_e1472 - _e1088) * (_e1472 + _e1088)), 0f));
                                let _e1495 = (_e1090 - _e1472);
                                let _e1497 = (_e1495 * (_e1090 + _e1472));
                                let _e1501 = sqrt(max((_e1497 + (_e1473 * _e1473)), 0f));
                                if (_e1473 > 0f) {
                                    phi_5831_ = (_e1497 / (_e1501 + _e1473));
                                } else {
                                    phi_5831_ = (_e1501 - _e1473);
                                }
                                let _e1507 = phi_5831_;
                                let _e1529 = textureSampleLevel(global_6, global_5, vec2<f32>(((0.5f / _e1485.x) + (clamp(((_e1507 - _e1495) / max(((_e1494 + _e1489) - _e1495), 0.001f)), 0f, 1f) * (1f - (1f / _e1485.x)))), ((0.5f / _e1485.y) + (clamp((_e1494 / _e1489), 0f, 1f) * (1f - (1f / _e1485.y))))), 0f);
                                phi_5832_ = _e1529.xyz;
                                break;
                            }
                        }
                        let _e1532 = phi_5832_;
                        phi_5840_ = mix(_e1380, mix(_e1380, ((((((((_e1315 * 0.31830987f) * max(_e1470, 0f)) * _e1532) * _e1175) * _e1162) + (_e1315 * (_e1426 * vec3<f32>(0.0625f, 0.0625f, 0.0625f)))) * _e1328) + (_e1319 * _e1330)), vec3(exp((-(_e1467) * ((dot(_e1429, vec3<f32>(0.299f, 0.587f, 0.114f)) * exp((-(_e1436) / _e1431))) * max(_e1433, 0f)))))), vec3(smoothstep(-0.004f, 0f, -(_e1009))));
                        break;
                    }
                }
                let _e1561 = phi_5840_;
                phi_5841_ = _e1561;
            }
            let _e1563 = phi_5841_;
            phi_5842_ = _e1563;
            if _e1313 {
                let _e1565 = global_4.member_15;
                let _e1567 = global_4.member_16;
                let _e1574 = global_4.member_11;
                let _e1576 = global_4.member_12;
                phi_5842_ = mix(_e1563, mix(_e1574, _e1576, vec3(_e1015)), vec3(clamp((1f - smoothstep(0f, max(mix(_e1565, _e1567, _e1015), 0.00001f), abs(_e1009))), 0f, 1f)));
            }
            let _e1583 = phi_5842_;
            let _e1586 = (((_e1583 + (((_e1175 * min((_e1162 / (3.1415927f * ((_e1163 * _e1163) + ((_e1163 * 0.05f) * (_e1163 * 0.25f))))), (32752f / max(_e1160, 0.000001f)))) * _e1086) * _e1152)) + _e1253) * _e1160);
            global_7 = vec4<f32>(_e1586.x, _e1586.y, _e1586.z, 1f);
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
