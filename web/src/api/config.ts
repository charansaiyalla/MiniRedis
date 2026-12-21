import { createApiClient, normalizeBaseUrl } from './client.ts';

// Where the MiniRedisServer API lives. Set VITE_API_BASE_URL at build time
// (see .env.example); without it the GUI talks to a server on this machine.
export const DEFAULT_API_BASE_URL = 'http://localhost:8080';

export const API_BASE_URL = normalizeBaseUrl(import.meta.env.VITE_API_BASE_URL || DEFAULT_API_BASE_URL);

export const apiClient = createApiClient(API_BASE_URL);
