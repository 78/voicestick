import { createI18n } from 'vue-i18n'
import zhCN from './zh-CN.json'
import enUS from './en-US.json'

const supportedLocales = ['zh-CN', 'en-US']

function getDefaultLocale() {
  try {
    const saved = localStorage.getItem('voicestick-locale')
    if (supportedLocales.includes(saved)) return saved
  } catch {
    // A browser may disable storage.
  }

  const primary = navigator.languages?.[0] || navigator.language || ''
  return /^zh(?:-|$)/i.test(primary) ? 'zh-CN' : 'en-US'
}

export function setLocale(locale) {
  if (!supportedLocales.includes(locale)) return
  i18n.global.locale.value = locale
  document.documentElement.lang = locale
  try {
    localStorage.setItem('voicestick-locale', locale)
  } catch {
    // The selection still applies to this visit.
  }
}

const i18n = createI18n({
  legacy: false,
  locale: getDefaultLocale(),
  fallbackLocale: 'en-US',
  messages: {
    'zh-CN': zhCN,
    'en-US': enUS,
  },
})

document.documentElement.lang = i18n.global.locale.value

export default i18n
