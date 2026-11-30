#pragma once

#include <cmath>

// The product of the TAA's exposure ratios since SR's history last restarted: Heat's scene color is pre-exposed, and SR only needs the
// exposure relative to its own history
class PreExposure
{
public:
   // Whether this frame's ratio takes the product out of the range SR handles well, so its history should restart. Without restarts it
   // drifted to 0.00026 over a night to day session (bright lights then reached SR as hundreds of millions).
   bool Drifts(float exposure_ratio) const
   {
      const float next = product * exposure_ratio;
      return !(next >= 1.f / kMaxDrift && next <= kMaxDrift);
   }

   // Once per SR draw
   float Update(float exposure_ratio, bool sr_history_resets)
   {
      if (sr_history_resets)
         product = 1.f;
      else
         product *= exposure_ratio;
      if (!std::isfinite(product) || product <= 0.f)
         product = 1.f;
      return product;
   }

   // For the Info tab
   float Get() const
   {
      return product;
   }

private:
   static constexpr float kMaxDrift = 16.f; // 4 stops either way

   float product = 1.f;
};
