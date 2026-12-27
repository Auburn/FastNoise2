#include <cfloat>

#include "Blends.h"

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Add, SIMD> final : public virtual Add, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->CombineSourceValues( std::tie( mLHS, mRHS ), []( float32v a, float32v b ) { return a + b; }, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Subtract, SIMD> final : public virtual Subtract, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->CombineSourceValues( std::tie( mLHS, mRHS ), []( float32v a, float32v b ) { return a - b; }, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Multiply, SIMD> final : public virtual Multiply, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        if( !mRHS.simdGeneratorPtr )
        {
            return this->CombineSourceValues( std::tie( mLHS, mRHS ), []( float32v a, float32v b ) { return a * b; }, seed, pos... );
        }

        float32v lhs = this->GetSourceValue( mLHS, seed, pos... );

        // 0 * rhs == 0, skip evaluating RHS if LHS is 0 in every lane (e.g. masked regions)
        mask32v isUsed = lhs != float32v( 0 );
        if( !FS::AnyMask( isUsed ) )
        {
            return lhs;
        }

        // Masked so that a lane doesn't depend on the others if RHS is infinite or NaN there
        return FS::Masked( isUsed, lhs * this->GetSourceValue( mRHS, seed, pos... ) );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Divide, SIMD> final : public virtual Divide, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v lhs = this->GetSourceValue( mLHS, seed, pos... );

        // One scalar division instead of a vector one, which compilers can turn into an approximation that is NaN for a RHS of 0
        if( !mRHS.simdGeneratorPtr )
        {
            return lhs * float32v( 1 / mRHS.constant );
        }

        return lhs / this->GetSourceValue( mRHS, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Modulus, SIMD> final : public virtual Modulus, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        // Not CombineSourceValues: clang compiles a constant RHS that is read before the LHS call to other code, which changes the output
        float32v a = this->GetSourceValue( mLHS, seed, pos... );
        float32v b = this->GetSourceValue( mRHS, seed, pos... );

        return FS::Modulus( a, b );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<PowFloat, SIMD> final : public virtual PowFloat, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        auto op = []( float32v value, auto pow )
        {
            value = FS::Abs( value );

            // Constant exponent, products are several times faster than Pow
            if constexpr( std::is_same_v<decltype( pow ), float> )
            {
                if( pow == 2.0f )
                {
                    return value * value;
                }
                if( pow == 3.0f )
                {
                    return value * value * value;
                }
                if( pow == 4.0f )
                {
                    value *= value;
                    return value * value;
                }
            }

            return Pow( value, float32v( pow ) );
        };

        return this->CombineSourceValues( std::tie( mValue, mPow ), op, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<PowInt, SIMD> final : public virtual PowInt, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v value = this->GetSourceValue( mValue, seed, pos... );
        float32v pow = value * value;

        for( int i = 2; i < mPow; i++ )
        {
            pow *= value;
        }

        return pow;
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Min, SIMD> final : public virtual Min, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        // FS::Min( b, a ) is b if a is NaN, that also caps the NaN of a division by 0. Only reliable for a constant RHS: with a node clang
        // swaps the operands on some routes
        return this->CombineSourceValues( std::tie( mLHS, mRHS ), []( float32v a, float32v b ) { return FS::Min( b, a ); }, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Max, SIMD> final : public virtual Max, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->CombineSourceValues( std::tie( mLHS, mRHS ), []( float32v a, float32v b ) { return FS::Max( b, a ); }, seed, pos... ); // As Min
    }
};

static FS_FORCEINLINE float32v SmoothMin( float32v a, float32v b, float32v smoothness )
{
    smoothness = FS::Max( float32v( FLT_MIN ), FS::Abs( smoothness ) );

    float32v h = FS::Max( smoothness - FS::Abs( a - b ), float32v( 0.0f ) );

    h *= FS::Reciprocal( smoothness );

    return FS::FNMulAdd( float32v( 1.0f / 6.0f ), h * h * h * smoothness, FS::Min( a, b ) );
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<MinSmooth, SIMD> final : public virtual MinSmooth, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->CombineSourceValues( std::tie( mLHS, mRHS, mSmoothness ), []( float32v a, float32v b, float32v smoothness ) { return SmoothMin( a, b, smoothness ); }, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<MaxSmooth, SIMD> final : public virtual MaxSmooth, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->CombineSourceValues( std::tie( mLHS, mRHS, mSmoothness ), []( float32v a, float32v b, float32v smoothness ) { return -SmoothMin( -a, -b, smoothness ); }, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Fade, SIMD> final : public virtual Fade, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v fade = this->GetSourceValue( mFade, seed, pos... );
        float32v fadeMin = this->GetSourceValue( mFadeMin, seed, pos... );
        float32v fadeMax = this->GetSourceValue( mFadeMax, seed, pos... );

        float32v fadeRange = fadeMax - fadeMin;

        fade = ( fade - fadeMin ) / fadeRange;

        fade = FS::Max( float32v( 0 ), FS::Min( float32v( 1 ), fade ) );

        switch( mInterpolation )
        {
        case Interpolation::Linear:
            break;
        case Interpolation::Hermite:
            fade = InterpHermite( fade );
            break;
        case Interpolation::Quintic:
            fade = InterpQuintic( fade );
            break;
        }

        // Protect against nan from 0 range div
        fade = FS::Select( fadeRange == float32v( 0 ), float32v( 0.5f ), fade );

        float32v a = this->GetSourceValue( mA, seed, pos... );

        // Lerp( a, b, 0 ) == a, skip evaluating B if no lane needs it
        mask32v isUsed = fade != float32v( 0 );
        if( !FS::AnyMask( isUsed ) )
        {
            return a;
        }

        // Select so that a lane doesn't depend on the others if B is infinite or NaN there
        return FS::Select( isUsed, Lerp( a, this->GetSourceValue( mB, seed, pos... ), fade ), a );
    }
};
