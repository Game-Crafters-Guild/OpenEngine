using System.Linq;
using System.Reflection;
using NUnit.Framework;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// The managed entity is the engine's handle as an opaque value: the index and the version of a slot, all bits zero
    /// for no entity, the text <c>index:version</c>, and no member that gives a script a number or makes an entity
    /// from one.
    /// </summary>
    public class EntityTests
    {
        private const ulong kVersionOne = 1UL << 32;

        /// <summary><c>default(Entity)</c> is <see cref="Entity.None"/>, is not valid, and prints as <c>0:0</c>.</summary>
        [Test]
        public void DefaultEntityIsNone()
        {
            Assert.That(default(Entity), Is.EqualTo(Entity.None));
            Assert.That(default(Entity).IsValid, Is.False);
            Assert.That(Entity.None.ToString(), Is.EqualTo("0:0"));
        }

        /// <summary>A handle with version 0 is not valid, as the native handle's <c>IsValid()</c> says.</summary>
        [Test]
        public void AHandleWithVersionZeroIsNotValid()
        {
            Assert.That(Entity.FromBits(5UL).IsValid, Is.False);
            Assert.That(Entity.FromBits(kVersionOne | 5UL).IsValid, Is.True);
        }

        /// <summary>The text is the index, a colon and the version, for every index a 32-bit word holds.</summary>
        [Test]
        public void TheTextIsIndexColonVersion()
        {
            Assert.That(Entity.FromBits(kVersionOne | 5123UL).ToString(), Is.EqualTo("5123:1"));
            Assert.That(Entity.FromBits((7UL << 32) | 4294967294UL).ToString(), Is.EqualTo("4294967294:7"));
        }

        /// <summary>Two entities are equal only when both the index and the version are equal.</summary>
        [Test]
        public void EqualityReadsTheIndexAndTheVersion()
        {
            Entity entity = Entity.FromBits(kVersionOne | 5UL);
            Assert.That(entity == Entity.FromBits(kVersionOne | 5UL), Is.True);
            Assert.That(entity == Entity.FromBits((2UL << 32) | 5UL), Is.False, "the same slot, a later entity");
            Assert.That(entity != Entity.FromBits(kVersionOne | 6UL), Is.True, "the same version, another slot");
            Assert.That(entity.GetHashCode(), Is.EqualTo(Entity.FromBits(kVersionOne | 5UL).GetHashCode()));
        }

        /// <summary>
        /// The public surface has no field, no constructor that takes a number, and no member that gives the index, the
        /// version or a packed id: a script cannot read the numbers or build an entity the engine did not issue.
        /// </summary>
        [Test]
        public void EntityIsOpaque()
        {
            const BindingFlags kPublic = BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly;
            string[] members = typeof(Entity).GetMembers(kPublic).Select(member => member.Name).Distinct().OrderBy(name => name).ToArray();

            Assert.That(members, Is.EqualTo(new[]
            {
                "Equals", "get_IsValid", "get_None", "GetHashCode", "IsValid", "None", "op_Equality", "op_Inequality", "ToString",
            }.OrderBy(name => name).ToArray()));
            Assert.That(typeof(Entity).GetFields(kPublic), Is.Empty);
            Assert.That(typeof(Entity).GetConstructors(BindingFlags.Public | BindingFlags.Instance), Is.Empty);
        }
    }
}
