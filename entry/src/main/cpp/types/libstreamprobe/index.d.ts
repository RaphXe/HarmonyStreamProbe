export const queryHevc: () => string;

export const guestProcessAlive: (pid: number) => boolean;
export const connectGuestIme: (path: string, pid: number) => boolean;
export const sendGuestIme: (message: string) => boolean;
export const readGuestIme: () => string | undefined;
export const closeGuestIme: () => void;

export const startCloudSurface: (surfaceId: string, root: string) => boolean;
export const cloudSurfacePid: () => number;
