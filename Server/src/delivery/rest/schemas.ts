import { z } from "zod";
import { ClaimCode } from "../../domain/values/ClaimCode";
import { DeviceId } from "../../domain/values/DeviceId";

const deviceIdSchema = z.string().transform((value, ctx) => {
  try {
    return DeviceId.Parse(value);
  } catch (error) {
    ctx.addIssue({
      code: z.ZodIssueCode.custom,
      message: (error as Error).message,
    });
    return z.NEVER;
  }
});

const claimCodeSchema = z.string().transform((value, ctx) => {
  try {
    return ClaimCode.Parse(value);
  } catch (error) {
    ctx.addIssue({
      code: z.ZodIssueCode.custom,
      message: (error as Error).message,
    });
    return z.NEVER;
  }
});

export const postDeviceCheckInBodySchema = z.object({
  deviceId: deviceIdSchema,
});

export const postDeviceFinalizeClaimBodySchema = z.object({
  deviceId: deviceIdSchema,
  claimCode: claimCodeSchema,
});

export const postClaimIntentBodySchema = z.object({});

export const postCreateAccountBodySchema = z.object({
  accountDisplayName: z.string().min(1).max(120),
  ownerDisplayName: z.string().min(1).max(120),
});

export const postCreateAccountUserBodySchema = z.object({
  displayName: z.string().min(1).max(120),
  role: z.enum(["guardian", "child"]),
});

export type PostDeviceCheckInBody = z.infer<typeof postDeviceCheckInBodySchema>;
export type PostDeviceFinalizeClaimBody = z.infer<typeof postDeviceFinalizeClaimBodySchema>;
export type PostClaimIntentBody = z.infer<typeof postClaimIntentBodySchema>;
export type PostCreateAccountBody = z.infer<typeof postCreateAccountBodySchema>;
export type PostCreateAccountUserBody = z.infer<typeof postCreateAccountUserBodySchema>;
