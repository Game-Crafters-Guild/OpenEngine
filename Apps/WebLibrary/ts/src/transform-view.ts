// entity.transform: position, rotation, scale and parent over the Transform component's
// reflected position (three doubles) and basis (nine floats). Every access reads the engine; a
// position write changes only the position, and a rotation or scale write only the basis.

import type { Entity, TransformView } from '../opengine.js';
import {
    basisOf, composeMatrix, eulerDegreesFromQuat, matrixDeterminant3, matrixFromPositionBasis, matrixMultiply,
    matrixRotation, matrixScale, matrixSolveDirection, quatFromAxisDegrees, quatFromEulerDegrees, quatMultiply,
    type Mat3, type Mat4, type Quat, type Vec3,
} from './math.js';
import { LiveQuaternion } from './live-quaternion.js';
import { LiveVector3 } from './live-vector3.js';

/** What the view needs from its entity. */
export interface TransformAccess {
    /** The position in doubles, relative to the parent. */
    readPosition(): Vec3;
    writePosition(position: Vec3): void;
    /** Rotation times scale, column-major. */
    readBasis(): Mat3;
    writeBasis(basis: Mat3): void;
    readParent(): Entity | null;
    /** The entities whose parent is this one. */
    readChildren(): Entity[];
    /** The product of every parent's matrix, root first; identity for a root entity. */
    readParentWorldMatrix(): Mat4;
    writeParent(parent: Entity | null): void;
}

export class TransformViewImpl implements TransformView {
    readonly position: LiveVector3;
    /** Euler degrees, the editor inspector's X, Y, Z convention. */
    readonly rotation: LiveVector3;
    readonly quaternion: LiveQuaternion;
    readonly scale: LiveVector3;
    private readonly m_Access: TransformAccess;

    constructor(access: TransformAccess) {
        this.m_Access = access;
        this.position = new LiveVector3(() => access.readPosition(), (v) => access.writePosition(v));
        this.rotation = new LiveVector3(() => eulerDegreesFromQuat(matrixRotation(this.linear())),
            (v) => this.writeRotation(quatFromEulerDegrees(v[0], v[1], v[2])));
        this.quaternion = new LiveQuaternion(() => matrixRotation(this.linear()), (q) => this.writeRotation(q));
        this.scale = new LiveVector3(() => matrixScale(this.linear()), (v) => this.writeScale(v));
    }

    get parent(): Entity | null {
        return this.m_Access.readParent();
    }

    set parent(parent: Entity | null) {
        this.m_Access.writeParent(parent);
    }

    get children(): Entity[] {
        return this.m_Access.readChildren();
    }

    rotateX(degrees: number): this {
        return this.rotateLocal([1, 0, 0], degrees);
    }

    rotateY(degrees: number): this {
        return this.rotateLocal([0, 1, 0], degrees);
    }

    rotateZ(degrees: number): this {
        return this.rotateLocal([0, 0, 1], degrees);
    }

    rotateWorldY(degrees: number): this {
        // World +Y carried into the parent's space is the axis to turn about there. A mirroring
        // parent reverses the sense of a turn, so the angle flips with it. The turn multiplies the
        // basis on the left and leaves the position, so the entity turns about its own position
        // and keeps its own scale and mirroring. A parent scaled to zero or flattened has no such
        // axis (the solve divides by its zero determinant): no turn.
        const parentWorld = this.m_Access.readParentWorldMatrix();
        const [x, y, z] = matrixSolveDirection(parentWorld, [0, 1, 0]);
        const length = Math.hypot(x, y, z);
        if (!Number.isFinite(length) || length === 0) return this;
        const angle = matrixDeterminant3(parentWorld) < 0 ? -degrees : degrees;
        const turn = composeMatrix([0, 0, 0], quatFromAxisDegrees([x / length, y / length, z / length], angle), [1, 1, 1]);
        this.m_Access.writeBasis(basisOf(matrixMultiply(turn, this.linear())));
        return this;
    }

    /** The basis as an affine matrix with no translation. */
    private linear(): Mat4 {
        return matrixFromPositionBasis([0, 0, 0], this.m_Access.readBasis());
    }

    private rotateLocal(axis: Vec3, degrees: number): this {
        const m = this.linear();
        this.writeBasisOf(quatMultiply(matrixRotation(m), quatFromAxisDegrees(axis, degrees)), matrixScale(m));
        return this;
    }

    private writeRotation(q: Quat): void {
        this.writeBasisOf(q, matrixScale(this.linear()));
    }

    private writeScale(v: Vec3): void {
        this.writeBasisOf(matrixRotation(this.linear()), v);
    }

    private writeBasisOf(q: Quat, scale: Vec3): void {
        this.m_Access.writeBasis(basisOf(composeMatrix([0, 0, 0], q, scale)));
    }
}
