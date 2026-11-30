import { defineConfig } from 'vite'
import vue from '@vitejs/plugin-vue'

export default defineConfig({
  base: '/voicestick/',
  // The release bucket allows the production Pages origin. Serve the same bytes
  // through Vite on localhost when testing the Web Serial flasher.
  server: {
    proxy: {
      '/sf32-release/': {
        target: 'https://xiaozhi-voice-assistant.oss-cn-shenzhen.aliyuncs.com',
        changeOrigin: true,
        rewrite: path => path.replace(/^\/sf32-release\//, '/voicestick/firmwares/voicestick_sf32/'),
      },
    },
  },
  plugins: [vue()],
})
