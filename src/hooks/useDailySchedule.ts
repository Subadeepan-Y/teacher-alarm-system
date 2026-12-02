'use client'

import { useState, useEffect, useCallback } from 'react'
import { createClient } from '@/lib/supabase/client'

const REVIEWED_PREFIX = 'daily_reviewed_'

export function useDailySchedule(date: string) {
  const [dailySubjects, setDailySubjects] = useState<Record<string, string> | null>(null)
  const [loading, setLoading] = useState(true)
  const [exists, setExists] = useState(false)

  const fetchDaily = useCallback(async (cancelledRef?: { current: boolean }) => {
    const supabase = createClient()
    const { data: { user } } = await supabase.auth.getUser()
    if (!user || cancelledRef?.current) {
      if (!cancelledRef?.current) setLoading(false)
      return
    }

    const { data } = await supabase
      .from('daily_schedules')
      .select('periods')
      .eq('user_id', user.id)
      .eq('date', date)
      .maybeSingle()

    if (cancelledRef?.current) return

    if (data) {
      const map: Record<string, string> = {}
      for (const p of (data.periods as { periodTime: string; subject: string }[])) {
        map[p.periodTime] = p.subject
      }
      setDailySubjects(map)
      setExists(true)
      localStorage.setItem(REVIEWED_PREFIX + date, 'true')
    } else if (localStorage.getItem(REVIEWED_PREFIX + date)) {
      setExists(true)
    }
    setLoading(false)
  }, [date])

  useEffect(() => {
    const cancelledRef = { current: false }
    void fetchDaily(cancelledRef)

    const onFocus = () => {
      if (document.visibilityState === 'visible') void fetchDaily(cancelledRef)
    }
    const poll = setInterval(() => {
      if (document.visibilityState === 'visible') void fetchDaily(cancelledRef)
    }, 10000)
    window.addEventListener('focus', onFocus)
    document.addEventListener('visibilitychange', onFocus)

    let channel: { unsubscribe: () => void } | null = null
    try {
      const supabase = createClient()
      channel = supabase
        .channel(`daily-schedules-${date}`)
        .on('postgres_changes', { event: '*', schema: 'public', table: 'daily_schedules' }, () => {
          void fetchDaily(cancelledRef)
        })
        .subscribe()
    } catch {
      /* ignore realtime errors, polling handles it */
    }

    return () => {
      cancelledRef.current = true
      clearInterval(poll)
      window.removeEventListener('focus', onFocus)
      document.removeEventListener('visibilitychange', onFocus)
      if (channel) channel.unsubscribe()
    }
  }, [date, fetchDaily])

  const save = useCallback(async (subjects: Record<string, string>) => {
    const supabase = createClient()
    const { data: { user } } = await supabase.auth.getUser()
    if (!user) return

    const periods = Object.entries(subjects).map(([periodTime, subject]) => ({ periodTime, subject }))

    const { error } = await supabase.from('daily_schedules').upsert(
      { user_id: user.id, date, periods, reviewed_at: new Date().toISOString() },
      { onConflict: 'user_id,date' },
    )
    if (error) console.error('Daily schedule save error:', error.message)

    setDailySubjects(subjects)
    setExists(true)
    localStorage.setItem(REVIEWED_PREFIX + date, 'true')
  }, [date])

  return { dailySubjects, loading, exists, save }
}
