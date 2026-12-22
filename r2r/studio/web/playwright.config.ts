import { defineConfig } from '@playwright/test'
const port = Number(process.env.STUDIO_TEST_PORT || 4173)
export default defineConfig({
  testDir: './e2e', fullyParallel: false, workers: 1,
  use: { baseURL: `http://127.0.0.1:${port}`, viewport: { width: 1560, height: 1000 },
    launchOptions: { executablePath: process.env.STUDIO_CHROME, args: ['--no-sandbox'] },
    screenshot: 'only-on-failure', trace: 'retain-on-failure' },
  webServer: { command: `npm run preview -- --port ${port}`, url: `http://127.0.0.1:${port}`, reuseExistingServer: !process.env.CI, timeout: 30000 },
})
