struct type_7 {
    member: array<vec4<f32>>,
}

struct type_12 {
    member: array<u32>,
}

struct type_21 {
    member: u32,
}

struct type_24 {
    member: u32,
    member_1: u32,
    member_2: f32,
    member_3: u32,
}

struct type_26 {
    member: array<type_24>,
}

struct type_31 {
    member: u32,
    member_1: u32,
    member_2: u32,
    member_3: u32,
    member_4: u32,
    member_5: u32,
    member_6: u32,
    member_7: u32,
    member_8: u32,
    member_9: u32,
    member_10: array<u32, 2>,
    member_11: mat4x4<f32>,
    member_12: array<u32, 4>,
}

struct type_33 {
    member: array<type_31>,
}

struct type_37 {
    member: f32,
    member_1: u32,
    member_2: u32,
    member_3: u32,
    member_4: u32,
    member_5: u32,
    member_6: u32,
    member_7: array<u32, 9>,
}

struct type_39 {
    member: array<type_37>,
}

@group(0) @binding(5)
var<storage, read_write> global: type_7;
@group(0) @binding(1)
var<storage> global_1: type_12;
@group(0) @binding(3)
var<storage> global_2: type_12;
var<workgroup> global_3: array<vec4<f32>, 768>;
var<private> global_4: vec3<u32>;
@group(3) @binding(0)
var<uniform> global_5: type_21;
@group(0) @binding(4)
var<storage> global_6: type_26;
@group(0) @binding(0)
var<storage> global_7: type_33;
@group(0) @binding(2)
var<storage> global_8: type_39;
var<private> global_9: u32;

fn function_() {
    var phi_4565_: u32;
    var phi_4566_: u32;
    var phi_1659_: bool;
    var phi_4591_: vec3<f32>;
    var phi_4588_: vec4<f32>;
    var phi_4585_: vec3<f32>;
    var phi_4579_: bool;
    var phi_4576_: u32;
    var phi_4600_: u32;
    var local: u32;
    var local_1: u32;
    var phi_4602_: u32;
    var local_2: u32;
    var phi_4605_: u32;
    var phi_4606_: f32;
    var phi_4614_: vec3<f32>;
    var phi_4613_: vec3<f32>;
    var phi_4610_: vec4<f32>;
    var phi_4608_: vec4<f32>;
    var phi_4607_: f32;
    var phi_4609_: vec4<f32>;
    var phi_4639_: vec4<f32>;
    var phi_4638_: vec4<f32>;
    var phi_4658_: vec3<f32>;
    var phi_4657_: vec3<f32>;
    var phi_4651_: vec3<f32>;
    var phi_4637_: vec4<f32>;
    var phi_4643_: vec3<f32>;
    var phi_4629_: vec4<f32>;
    var phi_4612_: vec3<f32>;
    var phi_4659_: bool;
    var phi_4642_: vec3<f32>;
    var phi_4628_: vec4<f32>;
    var phi_4611_: vec3<f32>;
    var phi_4589_: vec3<f32>;
    var phi_4586_: vec4<f32>;
    var phi_4583_: vec3<f32>;
    var phi_4577_: bool;
    var phi_4598_: mat4x4<f32>;
    var phi_4567_: u32;
    var phi_4568_: u32;
    var phi_4572_: u32;
    var phi_4570_: u32;
    var local_3: vec3<f32>;
    var local_4: vec4<f32>;
    var local_5: vec3<f32>;
    var local_6: bool;
    var local_7: u32;
    var local_8: vec3<f32>;
    var local_9: vec4<f32>;
    var local_10: vec3<f32>;
    var local_11: bool;

    let _e57 = global_4[0u];
    let _e59 = global_5.member;
    let _e60 = (_e57 < _e59);
    let _e63 = min(_e57, (max(_e59, 1u) - 1u));
    let _e66 = global_6.member[_e63];
    let _e73 = global_7.member[_e66.member];
    let _e86 = global_8.member[_e66.member_1];
    if _e60 {
        phi_4565_ = min(_e73.member, 256u);
    } else {
        phi_4565_ = 0u;
    }
    let _e95 = phi_4565_;
    let _e96 = global_9;
    phi_4566_ = _e96;
    loop {
        let _e98 = phi_4566_;
        if (_e98 < _e95) {
            let _e101 = (_e73.member_4 + (_e98 * 10u));
            let _e104 = global_1.member[_e101];
            let _e109 = global_1.member[(_e101 + 1u)];
            let _e114 = global_1.member[(_e101 + 2u)];
            let _e116 = vec3<f32>(bitcast<f32>(_e104), bitcast<f32>(_e109), bitcast<f32>(_e114));
            let _e120 = global_1.member[(_e101 + 3u)];
            let _e125 = global_1.member[(_e101 + 4u)];
            let _e130 = global_1.member[(_e101 + 5u)];
            let _e135 = global_1.member[(_e101 + 6u)];
            let _e137 = vec4<f32>(bitcast<f32>(_e120), bitcast<f32>(_e125), bitcast<f32>(_e130), bitcast<f32>(_e135));
            let _e141 = global_1.member[(_e101 + 7u)];
            let _e146 = global_1.member[(_e101 + 8u)];
            let _e151 = global_1.member[(_e101 + 9u)];
            let _e153 = vec3<f32>(bitcast<f32>(_e141), bitcast<f32>(_e146), bitcast<f32>(_e151));
            let _e157 = global_1.member[(_e73.member_9 + _e98)];
            let _e158 = (_e86.member_1 > 0u);
            phi_1659_ = _e158;
            if _e158 {
                phi_1659_ = (_e157 < _e86.member_6);
            }
            let _e161 = phi_1659_;
            phi_4589_ = _e153;
            phi_4586_ = _e137;
            phi_4583_ = _e116;
            phi_4577_ = false;
            if _e161 {
                let _e165 = global_2.member[(_e86.member_4 + _e157)];
                let _e169 = global_2.member[(_e86.member_5 + _e157)];
                phi_4591_ = _e153;
                phi_4588_ = _e137;
                phi_4585_ = _e116;
                phi_4579_ = false;
                phi_4576_ = 0u;
                loop {
                    let _e171 = phi_4591_;
                    let _e173 = phi_4588_;
                    let _e175 = phi_4585_;
                    let _e177 = phi_4579_;
                    let _e179 = phi_4576_;
                    local_8 = _e171;
                    local_9 = _e173;
                    local_10 = _e175;
                    local_11 = _e177;
                    if (_e179 < _e169) {
                        let _e183 = (_e86.member_2 + ((_e165 + _e179) * 4u));
                        switch bitcast<i32>(0u) {
                            default: {
                                let _e188 = global_2.member[(_e183 + 1u)];
                                let _e192 = global_2.member[(_e183 + 2u)];
                                let _e196 = global_2.member[(_e183 + 3u)];
                                if (_e196 == 0u) {
                                    phi_4659_ = _e177;
                                    phi_4642_ = _e171;
                                    phi_4628_ = _e173;
                                    phi_4611_ = _e175;
                                    break;
                                }
                                let _e198 = (_e188 & 3u);
                                let _e199 = (_e86.member_3 + _e192);
                                phi_4600_ = 0u;
                                loop {
                                    let _e201 = phi_4600_;
                                    local = _e201;
                                    local_1 = _e201;
                                    local_2 = _e201;
                                    local_7 = _e201;
                                    if (_e201 < _e196) {
                                        let _e207 = global_2.member[(_e199 + (_e201 * 28u))];
                                        if (bitcast<f32>(_e207) > _e66.member_2) {
                                            break;
                                        }
                                        continue;
                                    } else {
                                        break;
                                    }
                                    continuing {
                                        phi_4600_ = (_e201 + bitcast<u32>(1i));
                                    }
                                }
                                let _e213 = local;
                                if (_e213 == 0u) {
                                    phi_4602_ = 0u;
                                } else {
                                    let _e216 = local_1;
                                    phi_4602_ = (_e216 - 1u);
                                }
                                let _e219 = phi_4602_;
                                let _e221 = local_2;
                                let _e1316 = local_7;
                                phi_4605_ = _e1316;
                                if (_e221 >= _e196) {
                                    phi_4605_ = (_e196 - 1u);
                                }
                                let _e225 = phi_4605_;
                                let _e227 = (_e199 + (_e219 * 28u));
                                let _e229 = (_e199 + (_e225 * 28u));
                                let _e232 = global_2.member[_e227];
                                let _e233 = bitcast<f32>(_e232);
                                let _e236 = global_2.member[_e229];
                                let _e238 = (bitcast<f32>(_e236) - _e233);
                                if (_e238 > 0f) {
                                    phi_4606_ = clamp(((_e66.member_2 - _e233) / _e238), 0f, 1f);
                                } else {
                                    phi_4606_ = 0f;
                                }
                                let _e244 = phi_4606_;
                                let _e248 = global_2.member[(_e227 + 27u)];
                                let _e251 = ((_e248 == 0u) || (_e244 <= 0f));
                                if (_e198 == 0u) {
                                    let _e256 = global_2.member[(_e227 + 1u)];
                                    let _e257 = bitcast<f32>(_e256);
                                    let _e261 = global_2.member[(_e227 + 2u)];
                                    let _e262 = bitcast<f32>(_e261);
                                    let _e266 = global_2.member[(_e227 + 3u)];
                                    let _e267 = bitcast<f32>(_e266);
                                    let _e268 = vec3<f32>(_e257, _e262, _e267);
                                    if _e251 {
                                        phi_4613_ = _e268;
                                    } else {
                                        if (_e248 == 2u) {
                                            let _e273 = global_2.member[(_e229 + 1u)];
                                            let _e274 = bitcast<f32>(_e273);
                                            let _e278 = global_2.member[(_e229 + 2u)];
                                            let _e279 = bitcast<f32>(_e278);
                                            let _e283 = global_2.member[(_e229 + 3u)];
                                            let _e284 = bitcast<f32>(_e283);
                                            let _e288 = global_2.member[(_e227 + 15u)];
                                            let _e293 = global_2.member[(_e227 + 23u)];
                                            let _e298 = global_2.member[(_e229 + 11u)];
                                            let _e303 = global_2.member[(_e229 + 19u)];
                                            let _e313 = (_e244 * _e244);
                                            let _e314 = (_e313 * _e244);
                                            let _e315 = (1f - _e244);
                                            let _e316 = (_e315 * _e315);
                                            let _e317 = (_e316 * _e315);
                                            let _e320 = ((3f * _e316) * _e244);
                                            let _e324 = ((3f * _e315) * _e313);
                                            let _e332 = global_2.member[(_e227 + 16u)];
                                            let _e337 = global_2.member[(_e227 + 24u)];
                                            let _e342 = global_2.member[(_e229 + 12u)];
                                            let _e347 = global_2.member[(_e229 + 20u)];
                                            let _e367 = global_2.member[(_e227 + 17u)];
                                            let _e372 = global_2.member[(_e227 + 25u)];
                                            let _e377 = global_2.member[(_e229 + 13u)];
                                            let _e382 = global_2.member[(_e229 + 21u)];
                                            phi_4614_ = vec3<f32>(((((_e317 * _e257) + (_e320 * (_e257 + (bitcast<f32>(_e288) * (_e238 * clamp(bitcast<f32>(_e293), 0.05f, 0.49f)))))) + (_e324 * (_e274 - (bitcast<f32>(_e298) * (_e238 * clamp(bitcast<f32>(_e303), 0.05f, 0.49f)))))) + (_e314 * _e274)), ((((_e317 * _e262) + (_e320 * (_e262 + (bitcast<f32>(_e332) * (_e238 * clamp(bitcast<f32>(_e337), 0.05f, 0.49f)))))) + (_e324 * (_e279 - (bitcast<f32>(_e342) * (_e238 * clamp(bitcast<f32>(_e347), 0.05f, 0.49f)))))) + (_e314 * _e279)), ((((_e317 * _e267) + (_e320 * (_e267 + (bitcast<f32>(_e367) * (_e238 * clamp(bitcast<f32>(_e372), 0.05f, 0.49f)))))) + (_e324 * (_e284 - (bitcast<f32>(_e377) * (_e238 * clamp(bitcast<f32>(_e382), 0.05f, 0.49f)))))) + (_e314 * _e284)));
                                        } else {
                                            let _e403 = global_2.member[(_e229 + 1u)];
                                            let _e408 = global_2.member[(_e229 + 2u)];
                                            let _e413 = global_2.member[(_e229 + 3u)];
                                            phi_4614_ = mix(_e268, vec3<f32>(bitcast<f32>(_e403), bitcast<f32>(_e408), bitcast<f32>(_e413)), vec3(_e244));
                                        }
                                        let _e419 = phi_4614_;
                                        phi_4613_ = _e419;
                                    }
                                    let _e421 = phi_4613_;
                                    phi_4643_ = _e171;
                                    phi_4629_ = _e173;
                                    phi_4612_ = _e421;
                                } else {
                                    if (_e198 == 1u) {
                                        let _e426 = global_2.member[(_e227 + 4u)];
                                        let _e427 = bitcast<f32>(_e426);
                                        let _e431 = global_2.member[(_e227 + 5u)];
                                        let _e432 = bitcast<f32>(_e431);
                                        let _e436 = global_2.member[(_e227 + 6u)];
                                        let _e437 = bitcast<f32>(_e436);
                                        let _e441 = global_2.member[(_e227 + 7u)];
                                        let _e442 = bitcast<f32>(_e441);
                                        let _e443 = vec4<f32>(_e427, _e432, _e437, _e442);
                                        if _e251 {
                                            if (_e248 == 2u) {
                                                phi_4610_ = normalize(_e443);
                                            } else {
                                                phi_4610_ = _e443;
                                            }
                                            let _e447 = phi_4610_;
                                            phi_4638_ = _e447;
                                        } else {
                                            if (_e248 == 2u) {
                                                let _e452 = global_2.member[(_e229 + 4u)];
                                                let _e453 = bitcast<f32>(_e452);
                                                let _e457 = global_2.member[(_e229 + 5u)];
                                                let _e458 = bitcast<f32>(_e457);
                                                let _e462 = global_2.member[(_e229 + 6u)];
                                                let _e463 = bitcast<f32>(_e462);
                                                let _e467 = global_2.member[(_e229 + 7u)];
                                                let _e468 = bitcast<f32>(_e467);
                                                let _e472 = global_2.member[(_e227 + 15u)];
                                                let _e477 = global_2.member[(_e227 + 23u)];
                                                let _e482 = global_2.member[(_e229 + 11u)];
                                                let _e487 = global_2.member[(_e229 + 19u)];
                                                let _e497 = (_e244 * _e244);
                                                let _e498 = (_e497 * _e244);
                                                let _e499 = (1f - _e244);
                                                let _e500 = (_e499 * _e499);
                                                let _e501 = (_e500 * _e499);
                                                let _e504 = ((3f * _e500) * _e244);
                                                let _e508 = ((3f * _e499) * _e497);
                                                let _e516 = global_2.member[(_e227 + 16u)];
                                                let _e521 = global_2.member[(_e227 + 24u)];
                                                let _e526 = global_2.member[(_e229 + 12u)];
                                                let _e531 = global_2.member[(_e229 + 20u)];
                                                let _e551 = global_2.member[(_e227 + 17u)];
                                                let _e556 = global_2.member[(_e227 + 25u)];
                                                let _e561 = global_2.member[(_e229 + 13u)];
                                                let _e566 = global_2.member[(_e229 + 21u)];
                                                let _e586 = global_2.member[(_e227 + 18u)];
                                                let _e591 = global_2.member[(_e227 + 26u)];
                                                let _e596 = global_2.member[(_e229 + 14u)];
                                                let _e601 = global_2.member[(_e229 + 22u)];
                                                phi_4639_ = normalize(vec4<f32>(((((_e501 * _e427) + (_e504 * (_e427 + (bitcast<f32>(_e472) * (_e238 * clamp(bitcast<f32>(_e477), 0.05f, 0.49f)))))) + (_e508 * (_e453 - (bitcast<f32>(_e482) * (_e238 * clamp(bitcast<f32>(_e487), 0.05f, 0.49f)))))) + (_e498 * _e453)), ((((_e501 * _e432) + (_e504 * (_e432 + (bitcast<f32>(_e516) * (_e238 * clamp(bitcast<f32>(_e521), 0.05f, 0.49f)))))) + (_e508 * (_e458 - (bitcast<f32>(_e526) * (_e238 * clamp(bitcast<f32>(_e531), 0.05f, 0.49f)))))) + (_e498 * _e458)), ((((_e501 * _e437) + (_e504 * (_e437 + (bitcast<f32>(_e551) * (_e238 * clamp(bitcast<f32>(_e556), 0.05f, 0.49f)))))) + (_e508 * (_e463 - (bitcast<f32>(_e561) * (_e238 * clamp(bitcast<f32>(_e566), 0.05f, 0.49f)))))) + (_e498 * _e463)), ((((_e501 * _e442) + (_e504 * (_e442 + (bitcast<f32>(_e586) * (_e238 * clamp(bitcast<f32>(_e591), 0.05f, 0.49f)))))) + (_e508 * (_e468 - (bitcast<f32>(_e596) * (_e238 * clamp(bitcast<f32>(_e601), 0.05f, 0.49f)))))) + (_e498 * _e468))));
                                            } else {
                                                let _e623 = global_2.member[(_e229 + 4u)];
                                                let _e628 = global_2.member[(_e229 + 5u)];
                                                let _e633 = global_2.member[(_e229 + 6u)];
                                                let _e638 = global_2.member[(_e229 + 7u)];
                                                let _e640 = vec4<f32>(bitcast<f32>(_e623), bitcast<f32>(_e628), bitcast<f32>(_e633), bitcast<f32>(_e638));
                                                switch bitcast<i32>(0u) {
                                                    default: {
                                                        let _e642 = dot(_e443, _e640);
                                                        phi_4608_ = _e640;
                                                        phi_4607_ = _e642;
                                                        if (_e642 < 0f) {
                                                            phi_4608_ = -(_e640);
                                                            phi_4607_ = -(_e642);
                                                        }
                                                        let _e647 = phi_4608_;
                                                        let _e649 = phi_4607_;
                                                        if (_e649 > 0.9995f) {
                                                            phi_4609_ = normalize(mix(_e443, _e647, vec4(_e244)));
                                                            break;
                                                        }
                                                        let _e655 = acos(clamp(_e649, -1f, 1f));
                                                        let _e656 = sin(_e655);
                                                        phi_4609_ = ((_e443 * (sin(((1f - _e244) * _e655)) / _e656)) + (_e647 * (sin((_e244 * _e655)) / _e656)));
                                                        break;
                                                    }
                                                }
                                                let _e668 = phi_4609_;
                                                phi_4639_ = _e668;
                                            }
                                            let _e670 = phi_4639_;
                                            phi_4638_ = _e670;
                                        }
                                        let _e672 = phi_4638_;
                                        phi_4651_ = _e171;
                                        phi_4637_ = _e672;
                                    } else {
                                        let _e676 = global_2.member[(_e227 + 8u)];
                                        let _e677 = bitcast<f32>(_e676);
                                        let _e681 = global_2.member[(_e227 + 9u)];
                                        let _e682 = bitcast<f32>(_e681);
                                        let _e686 = global_2.member[(_e227 + 10u)];
                                        let _e687 = bitcast<f32>(_e686);
                                        let _e688 = vec3<f32>(_e677, _e682, _e687);
                                        if _e251 {
                                            phi_4657_ = _e688;
                                        } else {
                                            if (_e248 == 2u) {
                                                let _e693 = global_2.member[(_e229 + 8u)];
                                                let _e694 = bitcast<f32>(_e693);
                                                let _e698 = global_2.member[(_e229 + 9u)];
                                                let _e699 = bitcast<f32>(_e698);
                                                let _e703 = global_2.member[(_e229 + 10u)];
                                                let _e704 = bitcast<f32>(_e703);
                                                let _e708 = global_2.member[(_e227 + 15u)];
                                                let _e713 = global_2.member[(_e227 + 23u)];
                                                let _e718 = global_2.member[(_e229 + 11u)];
                                                let _e723 = global_2.member[(_e229 + 19u)];
                                                let _e733 = (_e244 * _e244);
                                                let _e734 = (_e733 * _e244);
                                                let _e735 = (1f - _e244);
                                                let _e736 = (_e735 * _e735);
                                                let _e737 = (_e736 * _e735);
                                                let _e740 = ((3f * _e736) * _e244);
                                                let _e744 = ((3f * _e735) * _e733);
                                                let _e752 = global_2.member[(_e227 + 16u)];
                                                let _e757 = global_2.member[(_e227 + 24u)];
                                                let _e762 = global_2.member[(_e229 + 12u)];
                                                let _e767 = global_2.member[(_e229 + 20u)];
                                                let _e787 = global_2.member[(_e227 + 17u)];
                                                let _e792 = global_2.member[(_e227 + 25u)];
                                                let _e797 = global_2.member[(_e229 + 13u)];
                                                let _e802 = global_2.member[(_e229 + 21u)];
                                                phi_4658_ = vec3<f32>(((((_e737 * _e677) + (_e740 * (_e677 + (bitcast<f32>(_e708) * (_e238 * clamp(bitcast<f32>(_e713), 0.05f, 0.49f)))))) + (_e744 * (_e694 - (bitcast<f32>(_e718) * (_e238 * clamp(bitcast<f32>(_e723), 0.05f, 0.49f)))))) + (_e734 * _e694)), ((((_e737 * _e682) + (_e740 * (_e682 + (bitcast<f32>(_e752) * (_e238 * clamp(bitcast<f32>(_e757), 0.05f, 0.49f)))))) + (_e744 * (_e699 - (bitcast<f32>(_e762) * (_e238 * clamp(bitcast<f32>(_e767), 0.05f, 0.49f)))))) + (_e734 * _e699)), ((((_e737 * _e687) + (_e740 * (_e687 + (bitcast<f32>(_e787) * (_e238 * clamp(bitcast<f32>(_e792), 0.05f, 0.49f)))))) + (_e744 * (_e704 - (bitcast<f32>(_e797) * (_e238 * clamp(bitcast<f32>(_e802), 0.05f, 0.49f)))))) + (_e734 * _e704)));
                                            } else {
                                                let _e823 = global_2.member[(_e229 + 8u)];
                                                let _e828 = global_2.member[(_e229 + 9u)];
                                                let _e833 = global_2.member[(_e229 + 10u)];
                                                phi_4658_ = mix(_e688, vec3<f32>(bitcast<f32>(_e823), bitcast<f32>(_e828), bitcast<f32>(_e833)), vec3(_e244));
                                            }
                                            let _e839 = phi_4658_;
                                            phi_4657_ = _e839;
                                        }
                                        let _e841 = phi_4657_;
                                        phi_4651_ = _e841;
                                        phi_4637_ = _e173;
                                    }
                                    let _e843 = phi_4651_;
                                    let _e845 = phi_4637_;
                                    phi_4643_ = _e843;
                                    phi_4629_ = _e845;
                                    phi_4612_ = _e175;
                                }
                                let _e847 = phi_4643_;
                                let _e849 = phi_4629_;
                                let _e851 = phi_4612_;
                                phi_4659_ = true;
                                phi_4642_ = _e847;
                                phi_4628_ = _e849;
                                phi_4611_ = _e851;
                                break;
                            }
                        }
                        let _e853 = phi_4659_;
                        let _e855 = phi_4642_;
                        let _e857 = phi_4628_;
                        let _e859 = phi_4611_;
                        local_3 = _e855;
                        local_4 = _e857;
                        local_5 = _e859;
                        local_6 = _e853;
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        let _e1298 = local_3;
                        phi_4591_ = _e1298;
                        let _e1301 = local_4;
                        phi_4588_ = _e1301;
                        let _e1304 = local_5;
                        phi_4585_ = _e1304;
                        let _e1307 = local_6;
                        phi_4579_ = _e1307;
                        phi_4576_ = (_e179 + bitcast<u32>(1i));
                    }
                }
                let _e1339 = local_8;
                phi_4589_ = _e1339;
                let _e1342 = local_9;
                phi_4586_ = _e1342;
                let _e1345 = local_10;
                phi_4583_ = _e1345;
                let _e1348 = local_11;
                phi_4577_ = _e1348;
            }
            let _e863 = phi_4589_;
            let _e865 = phi_4586_;
            let _e867 = phi_4583_;
            let _e869 = phi_4577_;
            if _e869 {
                let _e874 = (_e865.x + _e865.x);
                let _e875 = (_e865.y + _e865.y);
                let _e876 = (_e865.z + _e865.z);
                let _e877 = (_e865.x * _e874);
                let _e878 = (_e865.x * _e875);
                let _e879 = (_e865.x * _e876);
                let _e880 = (_e865.y * _e875);
                let _e881 = (_e865.y * _e876);
                let _e882 = (_e865.z * _e876);
                let _e883 = (_e865.w * _e874);
                let _e884 = (_e865.w * _e875);
                let _e885 = (_e865.w * _e876);
                let _e902 = (vec3<f32>((1f - (_e880 + _e882)), (_e878 + _e885), (_e879 - _e884)) * _e863.x);
                let _e908 = (vec3<f32>((_e878 - _e885), (1f - (_e877 + _e882)), (_e881 + _e883)) * _e863.y);
                let _e914 = (vec3<f32>((_e879 + _e884), (_e881 - _e883), (1f - (_e877 + _e880))) * _e863.z);
                phi_4598_ = mat4x4<f32>(vec4<f32>(_e902.x, _e902.y, _e902.z, 0f), vec4<f32>(_e908.x, _e908.y, _e908.z, 0f), vec4<f32>(_e914.x, _e914.y, _e914.z, 0f), vec4<f32>(_e867.x, _e867.y, _e867.z, 1f));
            } else {
                let _e925 = (_e73.member_5 + (_e98 * 16u));
                let _e928 = global_1.member[_e925];
                let _e933 = global_1.member[(_e925 + 1u)];
                let _e938 = global_1.member[(_e925 + 2u)];
                let _e943 = global_1.member[(_e925 + 3u)];
                let _e948 = global_1.member[(_e925 + 4u)];
                let _e953 = global_1.member[(_e925 + 5u)];
                let _e958 = global_1.member[(_e925 + 6u)];
                let _e963 = global_1.member[(_e925 + 7u)];
                let _e968 = global_1.member[(_e925 + 8u)];
                let _e973 = global_1.member[(_e925 + 9u)];
                let _e978 = global_1.member[(_e925 + 10u)];
                let _e983 = global_1.member[(_e925 + 11u)];
                let _e988 = global_1.member[(_e925 + 12u)];
                let _e993 = global_1.member[(_e925 + 13u)];
                let _e998 = global_1.member[(_e925 + 14u)];
                let _e1003 = global_1.member[(_e925 + 15u)];
                phi_4598_ = mat4x4<f32>(vec4<f32>(bitcast<f32>(_e928), bitcast<f32>(_e933), bitcast<f32>(_e938), bitcast<f32>(_e943)), vec4<f32>(bitcast<f32>(_e948), bitcast<f32>(_e953), bitcast<f32>(_e958), bitcast<f32>(_e963)), vec4<f32>(bitcast<f32>(_e968), bitcast<f32>(_e973), bitcast<f32>(_e978), bitcast<f32>(_e983)), vec4<f32>(bitcast<f32>(_e988), bitcast<f32>(_e993), bitcast<f32>(_e998), bitcast<f32>(_e1003)));
            }
            let _e1011 = phi_4598_;
            let _e1012 = (3u * _e98);
            global_3[_e1012] = vec4<f32>(_e1011[0].x, _e1011[1].x, _e1011[2].x, _e1011[3].x);
            global_3[(_e1012 + 1u)] = vec4<f32>(_e1011[0].y, _e1011[1].y, _e1011[2].y, _e1011[3].y);
            global_3[(_e1012 + 2u)] = vec4<f32>(_e1011[0].z, _e1011[1].z, _e1011[2].z, _e1011[3].z);
            continue;
        } else {
            break;
        }
        continuing {
            phi_4566_ = (_e98 + 64u);
        }
    }
    workgroupBarrier();
    if _e60 {
        let _e1049 = global_6.member[_e63].member;
        let _e1053 = global_7.member[_e1049].member_2;
        phi_4567_ = _e1053;
    } else {
        phi_4567_ = 0u;
    }
    let _e1055 = phi_4567_;
    phi_4568_ = 1u;
    loop {
        let _e1057 = phi_4568_;
        if (_e1057 < 64u) {
            if (_e1057 < _e1055) {
                let _e1060 = (_e73.member_8 + _e1057);
                let _e1063 = global_1.member[_e1060];
                let _e1067 = global_1.member[(_e1060 + 1u)];
                phi_4572_ = (_e1063 + _e96);
                loop {
                    let _e1071 = phi_4572_;
                    if (_e1071 < min(_e1067, _e95)) {
                        let _e1076 = global_1.member[(_e73.member_3 + _e1071)];
                        if (_e1076 < _e1071) {
                            let _e1078 = (3u * _e1076);
                            let _e1079 = (3u * _e1071);
                            let _e1081 = global_3[_e1078];
                            let _e1084 = global_3[(_e1078 + 1u)];
                            let _e1087 = global_3[(_e1078 + 2u)];
                            let _e1089 = global_3[_e1079];
                            let _e1092 = global_3[(_e1079 + 1u)];
                            let _e1095 = global_3[(_e1079 + 2u)];
                            global_3[_e1079] = ((((_e1089 * _e1081.x) + (_e1092 * _e1081.y)) + (_e1095 * _e1081.z)) + vec4<f32>(0f, 0f, 0f, _e1081.w));
                            global_3[(_e1079 + 1u)] = ((((_e1089 * _e1084.x) + (_e1092 * _e1084.y)) + (_e1095 * _e1084.z)) + vec4<f32>(0f, 0f, 0f, _e1084.w));
                            global_3[(_e1079 + 2u)] = ((((_e1089 * _e1087.x) + (_e1092 * _e1087.y)) + (_e1095 * _e1087.z)) + vec4<f32>(0f, 0f, 0f, _e1087.w));
                        }
                        continue;
                    } else {
                        break;
                    }
                    continuing {
                        phi_4572_ = (_e1071 + 64u);
                    }
                }
            }
            workgroupBarrier();
            continue;
        } else {
            break;
        }
        continuing {
            phi_4568_ = (_e1057 + bitcast<u32>(1i));
        }
    }
    phi_4570_ = _e96;
    loop {
        let _e1134 = phi_4570_;
        if (_e1134 < select(0u, _e73.member_1, _e60)) {
            let _e1139 = global_1.member[(_e73.member_7 + _e1134)];
            if (_e1139 < _e95) {
                let _e1142 = (_e73.member_6 + (_e1134 * 16u));
                let _e1145 = global_1.member[_e1142];
                let _e1150 = global_1.member[(_e1142 + 1u)];
                let _e1155 = global_1.member[(_e1142 + 2u)];
                let _e1160 = global_1.member[(_e1142 + 3u)];
                let _e1165 = global_1.member[(_e1142 + 4u)];
                let _e1170 = global_1.member[(_e1142 + 5u)];
                let _e1175 = global_1.member[(_e1142 + 6u)];
                let _e1180 = global_1.member[(_e1142 + 7u)];
                let _e1185 = global_1.member[(_e1142 + 8u)];
                let _e1190 = global_1.member[(_e1142 + 9u)];
                let _e1195 = global_1.member[(_e1142 + 10u)];
                let _e1200 = global_1.member[(_e1142 + 11u)];
                let _e1205 = global_1.member[(_e1142 + 12u)];
                let _e1210 = global_1.member[(_e1142 + 13u)];
                let _e1215 = global_1.member[(_e1142 + 14u)];
                let _e1220 = global_1.member[(_e1142 + 15u)];
                let _e1227 = (3u * _e1139);
                let _e1229 = global_3[_e1227];
                let _e1232 = global_3[(_e1227 + 1u)];
                let _e1235 = global_3[(_e1227 + 2u)];
                let _e1254 = ((_e73.member_11 * mat4x4<f32>(vec4<f32>(_e1229.x, _e1232.x, _e1235.x, 0f), vec4<f32>(_e1229.y, _e1232.y, _e1235.y, 0f), vec4<f32>(_e1229.z, _e1232.z, _e1235.z, 0f), vec4<f32>(_e1229.w, _e1232.w, _e1235.w, 1f))) * mat4x4<f32>(vec4<f32>(bitcast<f32>(_e1145), bitcast<f32>(_e1150), bitcast<f32>(_e1155), bitcast<f32>(_e1160)), vec4<f32>(bitcast<f32>(_e1165), bitcast<f32>(_e1170), bitcast<f32>(_e1175), bitcast<f32>(_e1180)), vec4<f32>(bitcast<f32>(_e1185), bitcast<f32>(_e1190), bitcast<f32>(_e1195), bitcast<f32>(_e1200)), vec4<f32>(bitcast<f32>(_e1205), bitcast<f32>(_e1210), bitcast<f32>(_e1215), bitcast<f32>(_e1220))));
                let _e1256 = (3u * (_e66.member_3 + _e1134));
                global.member[_e1256] = vec4<f32>(_e1254[0].x, _e1254[1].x, _e1254[2].x, _e1254[3].x);
                global.member[(_e1256 + 1u)] = vec4<f32>(_e1254[0].y, _e1254[1].y, _e1254[2].y, _e1254[3].y);
                global.member[(_e1256 + 2u)] = vec4<f32>(_e1254[0].z, _e1254[1].z, _e1254[2].z, _e1254[3].z);
            }
            continue;
        } else {
            break;
        }
        continuing {
            phi_4570_ = (_e1134 + 64u);
        }
    }
    return;
}

@compute @workgroup_size(64, 1, 1)
fn main(@builtin(workgroup_id) param: vec3<u32>, @builtin(local_invocation_index) param_1: u32) {
    global_4 = param;
    global_9 = param_1;
    function_();
}
